# 0091 — The delivery chain: conductor, stage workflows and their host contracts

- Status: proposed
- Date: 2026-12-09
- Author: Claude Code agent, workspace delivery chain piece e
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

Delivery chain piece e
([PRD R65 to R68](https://github.com/locusipse/products/blob/main/centurion/prd.md#delivery-chain))
is the conductor and the spec, plan, build, review and decide workflows, as
Centurion bundles over pieces a to d: the agent activity
([ADR-0085](0085-the-agent-activity.md)), the check activity and
`process.exec` ([ADR-0087](0087-check-activity-and-process-exec-contract.md)),
the workflow library ([ADR-0088](0088-the-workflow-library.md)) and gates,
steering and the workspace snapshot
([ADR-0089](0089-gates-steering-and-the-workspace-snapshot.md)).

No engine change is needed. What the pieces leave open, and this ADR decides:

1. `process.exec` takes its worktree from the grant, and the agent activity
   makes the worktree per root run. A check cannot run in the worktree the
   agent edited. ADR-0087 left the grant form for that to a later ADR.
2. A delivery run waits at gates for hours. The default run budget (ADR-0085
   section 3: a 30-minute deadline, 16 attempts, 1 MiB) cannot hold it.
3. The build must commit each step, once, and never fetch or push.
4. The plan, the findings and the verdict are data that decides what happens
   next, so they need schemas and a validator that fails closed.

Sections 2 to 7 describe what steps e2 to e5 build and are updated as each
lands. Sections 1 to 3 are built (steps e1 and e2), section 4 and the stage
bundles of section 5 with step e3, and the conductor and its gates (section 5)
with step e4; section 7 records the first live run (step e5). Each step
changes this ADR in the commit that changes the code.

## Decision

### 1. The root-run worktree grant for `process.exec`

The `worktree` limit of a `process.exec` grant takes exactly one of two forms.

- **The string form**, unchanged: an absolute path to an existing directory
  (ADR-0087 section 2).
- **The object form**: `{"root_run": true, "repository": "/abs/repo"}`. Its keys
  are closed. `root_run` must be `true` (`false`, a string or a missing key is
  refused) and `repository` is required. The repository is checked as the
  `agent.run` grant checks its own: an absolute, normalized path that is its
  own `realpath` and holds a `.git`. It is checked when the grant is parsed,
  at root start and on every call, as every `process.exec` limit is.

The two forms are exclusive: a grant has one `worktree` member, and the engine's
JSON keeps the last of a repeated key, so a grant cannot give both. An object
with a string path inside it, or a string form that carries the object's
members, fails on the unknown key.

**This amends ADR-0087 section 2 if accepted.** ADR-0087, accepted, reserves the
object form and refuses it in version 1, and leaves the grant form for a per-run
worktree to a later ADR. Its text is unchanged; it carries only a pointer to this
section. Accepting this ADR accepts the object form, the two new error codes
`worktree_missing` and `worktree_mismatch` (both not retryable), and keeping
`process.exec` at version 1 with the new form (open point 19).

**The worktree is resolved on every call.** The agent activity makes the root
run's worktree on its first call, so no path exists when the root starts. For
each call the capability asks the host for the path of the calling root run
(`agent_run::worktree_path(context.root_run_id_)`, from the same settings that
`agent.run` and `workspace.changes` use, so the three name one directory), then
checks it:

1. Nothing at the path is `worktree_missing`, as is a runtime that cannot name
   a path. This is the case before the run's first agent call.
2. The path must be a real directory, not a symlink and not a filesystem root,
   or the call is `worktree_mismatch`. The path is canonicalised.
3. `.git` must be a regular file that says `gitdir: <admin directory>`. The admin
   directory's `gitdir` file must point back at this `.git`, and its `commondir`
   must resolve to the git common directory of the grant's repository. Otherwise
   the call is `worktree_mismatch`.

`agent.run` and `workspace.changes` check the same fact by asking git
(`rev-parse --git-common-dir`). `process.exec` reads the three small files
instead, so that the capability starts no program of its own before the
command, and so that a test can lay a worktree out without git. A `.git` file
rewritten to another repository's admin directory, to another work tree's, or to
a directory that is no work tree, fails the comparison.

Neither failure is retryable. A call's `cwd` is then checked inside the
canonical worktree exactly as for a static one. Between the check and the
`fchdir` there is a window in which the directory can be swapped; it is the
accepted race of ADR-0087 section 2 and `process.exec` stays "not a sandbox".

**Where it is wired.** `exec::options::worktree_for_root_run_` carries the
resolver. `centurion::host::worktree_resolver(agent_run::options)` builds it,
`centurion::process::install` takes it, and `main.cpp` passes both the same
`agent_run::options`, so the one set of options serves every command that
evaluates runs: a local start, `serve` and the in-process continuation of a run
after a gate. A runtime built without a resolver refuses every call of such a
grant with `worktree_missing`.

The start-time policy checks the object form's keys and the repository and does
not look for a worktree, which does not exist yet. The static path checks apply
to the string form only. The capability's limits schema digest is unchanged: the
object form only adds a value that version 1 used to refuse.

### 2. The delivery start and its budget

Built (step e2). Centurion adds its own start command, `centurion delivery
start <bundle[@version]> [--input JSON] [--key K] [--effects JSON] [--wait]
[--timeout S] [--local]` (`src/cmds/centurion/delivery_start.cpp`). It is `run
start` with a per-start budget, through the engine's existing budget argument:
`bundle_start::budget_` in-process, and the `budget` argument of
`run.start_bundle` through a daemon that serves the database (`--local` is
refused then, as for `run start`). No engine change, and no runtime default
changes: `run start`, `script run` and every other start keep the ADR-0085
budget. `centurion::cmd::centurion::delivery_budget()` is the one place the
profile lives.

| Value | Delivery profile | Default |
|---|---|---|
| `run_deadline_ms` | 24 h (86 400 000), the engine's upper bound | 30 min |
| `attempt_ceiling` | 4096 | 16 |
| `input_bytes`, `result_bytes`, `evidence_bytes` | 16 MiB each | 1 MiB |
| `effect_log_bytes` | 256 MiB | 64 MiB |
| `activity_concurrency` | 4 | 4 |

The run deadline is absolute from the run's creation and is checked when an
activity is claimed, so the time a run waits at a gate counts (ADR-0089). The
profile covers a wait of up to 24 hours; a run held longer ends at its next
activity with `run_deadline_exceeded`, and the conductor escalates before that
(section 5, step e4). `--wait` with `--local` returns at the first gate: the run
is continued by `centurion serve`, which is where the in-process continuation of
section 1 matters.

Tests pin the recorded budget and effect ceiling against the profile, the daemon
path, that a plain `run start` keeps the defaults, and, under a clock lent to the
runtime's `drain`, that a wait of two hours at a gate leaves the next activity
running under the profile and ends it under the defaults. The 24-hour wait is
stated by a test with a 25-hour clock that ends the run.

### 3. `centurion.commit@1`

Built (step e2). A Lua activity (`lua/commit.lua`, surface
`lua-5.5-activity-v1`) over `process.exec`: effect class `idempotent`, required
and authorized capability `process.exec`, at most one attempt at a time (the
steps share one worktree and one index), 64 MiB of Lua memory. The input and
result schemas have `additionalProperties: false`, and their digests are pinned
in a test, as the check's are. The input gained the optional `base` while this
ADR is still proposed and unmerged, so the activity stays at version 1 and its
input schema digest changed in place: only local test and dogfood runs have
recorded the earlier digest. A change after this ADR is accepted is a new
activity version.

- **Input** `{message, step_key, branch?, base?}`, never argv. `message` is 1 to 16 384
  bytes, not blank, and may not hold a line that starts with `Centurion-Step:`
  in any case (the trailer is this activity's alone, and the lookup below trusts
  it). `step_key` is 1 to 160 characters of `A-Z a-z 0-9 . _ / -`. `branch` is a
  plain name of at most 128 characters: no leading `-`, no `..`, `//`, `.lock`
  end, `/.` or trailing `.` or `/`. `base` is a 40-digit lowercase commit hash,
  the commit the worktree began at (the snapshot's `base_commit`): the paths
  changed since it are counted (see "A commit stages no more than a gate names"
  below). Anything else, and any other key, is `invalid_input`.
- **Result** `{step_key, commit, branch, created}`: the commit's hash, HEAD's
  branch (`null` when HEAD is detached) and whether a commit carries the step.
- **Every git call** is `git -c core.hooksPath=/dev/null -c core.fsmonitor=false
  -c core.excludesFile=/dev/null -c core.attributesFile=/dev/null -c
  commit.gpgsign=false -c user.name=Centurion -c
  user.email=centurion@centurion.invalid <subcommand>` through `process.exec`,
  with argv[0] the bare name `git`, so the grant lists exactly one program whose
  basename is `git`. There is no `-s`, no sign-off, no fetch, pull, push, remote
  or clone. The commit is `commit --no-verify --no-gpg-sign -q -F - --trailer
  Centurion-Step=<step_key>`, the message on stdin.
- **Symlinks stay symlinks.**
  ADR-0085 made the worktree with `git -c core.symlinks=false worktree add`. Git
  does not keep a `-c` setting, so every later git call in the worktree, without
  the option, read each tracked symlink (`CLAUDE.md` -> `AGENTS.md` in both live
  runs) as a type change `T`; `git add -A` in this activity committed it as a
  plain file, and the snapshot a gate showed, which read with the option, listed
  nothing for it. The cause is that setting. This ADR drops it: the worktree is
  made with the repository's own `core.symlinks`, tracked symlinks check out as
  symlinks, and the snapshot, this activity and any plain git call (a person's
  `git status` there, a check that runs git) read them the same way. That
  **changes ADR-0085**, which wrote "symlinks off" beside "hooks off" without
  giving a reason. A reason such as "no tracked symlink leads an agent's tools out
  of the worktree" is only this ADR's inference, not recorded in ADR-0085; the
  agent's tools may now follow a tracked link that points outside the worktree
  (open point 14).
- **A commit stages no more than a gate names.** Every path the chain commits is
  named in a gate the person answers before the pull request, and in the pull
  request text. The numbers, one set for the commit and the gates
  (`LISTED_PATHS`, `LISTED_PATH_BYTES` in `lua/commit.lua`; `delivery.LISTED_PATHS`,
  `delivery.LISTED_PATH_BYTES` in `lua/delivery.lua`; tests in `commit.t.cpp` and
  `delivery.t.cpp` hold the two pairs together):
  - **at most 64 paths**, each **at most 100 bytes** and with no control
    character, so a gate's list (a line of at most 130 bytes each, under 8 KiB) fits
    the 15,000-byte gate text with room for the question. The 100 bytes are
    Centurion's own choice for that fit, not the snapshot's limit: the snapshot
    (`max_path_bytes` in `src/host/workspace_changes.cppm`) cuts a path only at
    1,024 bytes and lists up to 256 files and 32 KiB. A path of 101 to 1,024 bytes
    is whole in the snapshot and is refused all the same, by `listing_problem` and
    by the activity, as `path_not_listable`; so is a path git has to quote (a
    control character, a quote, a backslash), which a gate text would show
    differently from what it is. A snapshot within the limits is the whole list;
  - the count is of the paths changed **since the worktree's base**, not of one
    commit: the spec commit and the build's commits all pass `base` (the
    snapshot's `base_commit`; the conductor passes `snapshot.base_commit` to the
    spec commit as well), so the second of several build commits, which has no gate
    before it, is refused (`too_many_paths`) when the sum of all of them would pass
    what the `pr` gate names;
  - **the net diff is the union.** The `pr` gate and the pull request text list the
    snapshot, which is the net diff since the base, while the branch holds every
    path any commit touched. They are the same set only if no commit drops a path
    an earlier one changed. The activity therefore reads the paths touched since
    the base (`git log --name-only --no-renames <base>..HEAD`) and the staged set
    (`git diff --cached --name-only HEAD`) and refuses the commit with
    `path_dropped` when one of them is not in the net diff (`git diff --cached
    --name-only <base>`): a file a later step deletes, or returns to its base
    content, would stay in the branch's history and in no gate. A step that must
    remove what an earlier chain commit added is therefore refused and the run
    ends with `path_dropped`; a person makes that commit (open point 15). With
    this rule the counted set, the gate's list and the pull request's list are one
    set. Without `base` the paths count from HEAD and this is not checked, which
    holds only for the first commit of a worktree. Uncommitted work can still
    undo a committed path (a fix pass deletes a file an earlier step committed,
    then fails): the snapshot, which reads the worktree, no longer names it though
    the branch holds it. Before the escalate gate and the `pr` gate the conductor
    therefore reads the paths the commits changed (`git diff --name-only <base>
    <head>`, as one `centurion.check@1` call, which only reads) and ends the run
    with `path_dropped`, naming the path, when the snapshot does not list one.
    That read is one attempt of the run's own count (section 6). The snapshot
    itself can also come back as nothing (`git_failed`, or `no_worktree`): once
    the chain has committed, the conductor then ends the run with
    `workspace_unavailable`, since no gate or pull request text could name the
    paths of a branch it cannot read. "No worktree yet" is shown only while
    nothing was committed.
  After `add -A` the activity refuses and unstages everything when (a) a tracked
  path changed type (`type_change`; the activity cannot tell whether the agent
  meant it, and a person makes such a commit), (b) a path cannot be named
  (`path_not_listable`), (c) more than 64 paths changed (`too_many_paths`), or
  (d) a path an earlier commit since the base changed would no longer be named
  (`path_dropped`).
  The conductor shows the path list before the diff in every gate that shows the
  worktree (`delivery.render_gate`): the diff is cut first, then the question; the
  path list is never cut. When the snapshot holds more than 64 paths, or one it
  cannot name, **the run ends with `too_many_paths` or `path_not_listable` instead
  of asking the gate**, at the spec gate (nothing is committed), at the escalate
  gate and before the pr gate (the branch keeps what was committed; a person
  decides what to do with it). That is the named code the run ends with when a
  build's commits do not fit: it ends the run and does not present paths nobody
  saw. The pull request body lists every path (`delivery.render_pr`): the part
  before the list is cut to 4,500 bytes and the part after it to what is left of
  14,000, so only they are cut. What a gate listed and what a commit stages are
  the same set under these conditions only: a file the agent changes after the
  last snapshot (a fix pass) is staged and was not in that snapshot, though the
  commit counts it, and the user's other global git configuration is the residual
  difference (the snapshot sets `GIT_CONFIG_GLOBAL=/dev/null`, which a `-c` cannot
  do, and the grant passes `HOME`). The limit is small on purpose; open point 15
  asks whether a larger list should take a second gate page.
- **The steps.** (1) Look the trailer up: `git log -n 1000` with the commit hash
  and its `Centurion-Step` values, one per line. A commit that carries
  `step_key` is the answer: `{commit, created = true}`, whatever the worktree
  holds now. (2) Read HEAD's branch. If `branch` is given and HEAD is not on it,
  `git show-ref` first: a branch that exists is `branch_exists` (never a switch
  to or a reset of someone else's work); otherwise `git switch -c <branch>`. Being
  on the branch already counts as done. (3) `add -A`, the refusals above, then `diff --cached --quiet`:
  nothing staged is `{commit = HEAD, created = false}`. (4) The commit, a `once`
  call. (5) `rev-parse HEAD`.
- **Repeats.** Every call but the commit is `fresh` and `again`: it reads the
  repository as it is now and may run twice. A retry after a crash therefore
  finds a commit that landed (step 1) or a branch already switched (step 2), and
  returns what the first attempt would have. The positions of the calls shift
  when the switch is skipped, so the engine's memoization by position does not
  carry a finished commit across attempts; the lookup does. The commit call alone
  is `once`: if its outcome is unclear and the lookup shows no commit, the
  activity parks in `reconciliation_required` (engine ADR-0031), and a person
  decides. No `check` function is given, so a park is never settled by a guess.
- **Why a step key, not the run.** A Lua activity cannot read its run's id, so
  the trailer carries the step key the caller built. The caller makes it unique
  in the branch's history: the conductor builds it from the branch name, the
  stage and the step id. A key that repeats an old commit's returns that old
  commit as if it were this step's; that is the price of making a repeat safe.
- **Control characters.** `process.exec` writes control characters in output
  as `\uXXXX` text, so the log lookup is line-based and does not use separator
  bytes. A trailer value is unfolded onto one line, so a value cannot pass for
  the next commit's line.
- **Not covered.** `git add -A` runs the repository's own clean-filter drivers
  (a `.gitattributes` selects one and `.git/config` defines it); neither the
  hooks path nor the fsmonitor override stops that (ADR-0089). Hooks of the
  worktree and `core.fsmonitor` in the repository's or the user's config do not
  run; a `post-commit` or `commit-msg` hook of the repository does not run either,
  so the repository's own pre-commit checks never gate a chain commit. The
  `HOME` the grant passes is the host's, and git reads its global config from it
  (the `-c` options win for what they set).

### 4. The host module `centurion.delivery`

Built (step e3). `lua/delivery.lua` is embedded in the `host` library and
registered as the module `centurion.delivery` on every runtime beside
`centurion.workflow`, so a run freezes it with its source (engine ADR-0029). It is
pure: no call to the world, no state, and no raise for bad data. Every validator
returns the normalized value, or `nil` and a message, and a stage ends the run
on the message. What it holds:

- **Schemas** `delivery.schemas.plan`, `.findings` and `.verdict`, passed as the
  `schema` of an agent call, each at most 16 KiB minified (a test pins it). A
  model is not trusted to keep to its schema, so every reply is validated again.
- **The plan** is `{summary, steps}`: 1 to 12 steps, each `{id, title,
  instructions, commit, paths, checks}`. `id` is 1 to 32 of `a-z 0-9 _ -`, unique.
  `commit` is one line of at most 100 bytes. `paths` has at most 16 repository-
  relative paths. `checks` has at most 4 `{name, argv}`, with unique names and an
  argv of at most 16 words. All text is UTF-8 without control characters (an
  `instructions` or argument may hold line feeds and tabs). `validate_plan(plan,
  {check_programs, attempts_left?, fix_rounds?, acceptance?, lenses?})` refuses
  an unknown key at any level; a duplicate id; a path that is absolute, has a
  backslash, an empty, `.` or `..` segment, or a `.git` segment in any case; an
  `argv[1]` that has a slash, is not in `check_programs`, or is `git`; a plan over
  48 KiB encoded; and, when `attempts_left` is given, a plan whose worst case of
  attempts is more than what is left. `check_programs` is required, so a caller
  cannot skip the program check by omission.
- **The worst case of attempts** of a step is `(checks + 3) * (1 + fix_rounds) +
  2`: per pass an edit or fix call, each check, one `wf.changes` and one review
  call, and the commit with one retry. A round adds the acceptance checks and,
  for a review, one snapshot and one call per lens. Every call of the stages is
  made with one attempt, so the count is a bound and not an estimate. The
  conductor compares it with the attempts the run has left before each stage.
- **`render_plan`** is the plan as text for the `plan` gate, cut on a character
  boundary at 12 KiB with a marker that names where the full plan is: `[plan cut
  at N of M bytes; the full plan: centurion plan show <run> --revision R]`. The
  record of the plan is Centurion's store, not the history
  ([ADR-0093](0093-centurions-store-and-the-plan-table.md), proposed).
  `delivery.store_plan(plan)` is the pure builder of the value that
  `centurion.store@1` takes: closed keys, steps in position order.
- **Findings** `{summary, findings}`: at most 64 findings, each `{severity:
  blocking | major | minor | nit, scope: build | plan, title, detail, path?,
  line?}`. A `path` is held to the plan's path rule. A finding blocks when its
  severity is `blocking`, or `major` when `block_on_major` is set (open point 2).
- **The verdict** is the merged findings of a review plus the `actor`
  (`name@version`, required), the lenses, the round and `truncated`. Merging
  tags each finding with its lens, keeps the same finding from two lenses once,
  orders by severity and keeps 64.
- **`decide(state)`**, a pure function of `{acceptance, steps, verdict,
  incomplete?, round, max_rounds, block_on_major?}`:

  | Order | Condition | Action |
  |---|---|---|
  | 1 | The state, the verdict or the acceptance list cannot be read (acceptance must list 1 to 8 checks), the review gave no verdict, or a stage did not complete | `escalate` |
  | 2 | A blocking finding has scope `plan` | `rework_plan` |
  | 3 | A step failed after its fix rounds | `rework_plan` |
  | 4 | An acceptance check failed, or a blocking finding has scope `build` | `rework_build` |
  | 5 | Otherwise | `done` |

  A rework (rows 2 to 4) in the last round (`round >= max_rounds`) is
  `escalate`, and the reason names what it would have done. A plan-scope
  finding that is not blocking does not decide; it is shown. `done` needs every
  acceptance check passing, every step passing and no blocking finding, so a
  clean review with a failing acceptance check is `rework_build`, never `done`.
- **`rework_step(plan, findings)`** is the one step a rework round builds
  instead of the plan's steps: id `rework`, the findings in its instructions, the
  plan's checks once each (at most 8), commit subject `fix: address the review
  findings`.
- **Stage inputs** are read by `spec_input`, `plan_input`, `build_input` and
  `review_input`: every key is named, an unknown key is `invalid_input`, and each
  value has a bound (a task prompt 40 KiB, with the shape together; notes at most
  4 of 1 KiB; `max_call_usd` above 0 and at most 20; `fix_rounds` 0 to 3; a
  program list without `git`).
- **`clean_text(text, max, fallback?)`** turns any text into text a gate, a
  pull-request body or a note can carry: cut to `max` bytes on a character
  boundary, then without control characters (a line feed and a tab stay), and
  only its ASCII if what was kept is not UTF-8. Blank text becomes `fallback`.
  It cuts first and cleans in one pass of `regex`, because the engine charges
  every library call by the size of its string arguments (engine ADR-0007): a
  loop over the bytes of a text costs the square of its length, and a text over
  about 4 KB used the whole instruction budget of an evaluation. The cost is
  linear in `max`, and no byte past `max` is read. Because the cut comes first,
  control characters inside the first `max` bytes shorten the result.
  `note_text(note)` is `clean_text(note, 1000, "")` with `nil` for nothing left.

### 5. The contracts of the stages and the conductor

> **Amended, if accepted:** [ADR-0096](0096-delivery-records-in-the-store.md) (proposed) records the pull request, each review with its findings and each decision in Centurion's store, written by the conductor. The results below stay as by-products, and `centurion pr show` and `centurion review show` are the readers.

The five stage bundles are built (step e3) in `plugins/centurion/delivery/<stage>/`
with placeholders and an install guide. Each is named
`centurion-delivery-<stage>@1`, runs on `lua-5.5-v11`, and fails closed: an input
it refuses ends the run with `invalid_input`. The conductor is the root run and
starts a stage as a child with the capabilities the stage needs and no more.
Every prompt carries a `[stage:<name>]` tag (`spec`, `plan`, `build`,
`build-fix`, `build-review`, `review` with `[lens:<name>]`), which the fake claude
reads and a person reads in the history.

| Stage | Reads | Calls | Completes with |
|---|---|---|---|
| spec | `{prompt, shape, spec_path, repository_note?, notes?, model?, effort?, max_call_usd?, deadline_ms?}`; the prompt and the shape are at most 40 KiB together | One agent call with Read, Grep, Glob, Edit and Write; then `wf.changes` | `{actor, spec_path, file, summary, other_files, head, cost_usd}`; fails `spec_not_written` when the file is not in the worktree |
| plan | `{prompt, spec_path, check_programs, attempts_left, fix_rounds?, acceptance_count?, review_lenses?, rework?, notes?, ...}` | One read-only agent call with the plan schema; `validate_plan` | `{actor, plan, digest, worst_case_attempts, cost_usd}`; fails `invalid_plan` |
| build | `{prompt, plan, branch, check_programs, spec_path, plan_revision?, round?, fix_rounds?, rework?, block_on_major?, notes?, models...}`; the plan is validated again | Per step, see below | `{actor, passed, steps, skipped, head?, cost_usd}` |
| review | `{prompt, spec_path, plan_summary, lenses, round?, acceptance?, notes?, review_model?, ...}` | `wf.changes`; 1 to 3 lenses through `wf.parallel` (ADR-0015), read tools only | `{actor, verdict, files_changed, diff_truncated, cost_usd}`; fails `review_incomplete` or `invalid_findings` |
| decide | `{acceptance, steps, verdict?, incomplete?, round, max_rounds, block_on_major?}` | None | `{actor, action, reason, blocking, failing_checks, failed_steps}` |

- **Capabilities.** spec holds `agent.run` and `workspace.changes`: the design
  listed `agent.run` alone, but a stage that is to say whether its file was
  written has to read the worktree, and the read is the snapshot the conductor
  will also take before the gate. plan holds `agent.run`. build holds `agent.run`,
  `process.exec` (git for the commit, and the check programs) and
  `workspace.changes`. review holds `agent.run` and `workspace.changes`, and passes
  only Read, Grep and Glob. decide holds nothing.
- **Build, one step** (plan steps in order, one at a time, since they share the
  worktree): (1) an agent edit with Read, Grep, Glob, Edit and Write from the
  step's instructions; (2) the step's checks through `centurion.check@1`, each
  with one attempt; (3) when they pass, `wf.changes` and a read-only review of
  the step with the findings schema; (4) a failing check or a blocking finding of
  scope `build` starts a fix pass fed with the failing output (1.5 KiB each) or the
  findings, up to `fix_rounds` times (default 1), and a pass repeats 2 and 3; (5) a
  step that passes is committed once with `centurion.commit@1`, whose step key is
  `<branch>/p<plan revision>/r<round>/<step id>`, so a re-plan or another round
  never repeats a key. A step that fails after its fix passes is not committed and
  the build stops: the steps after it are `skipped`. A blocking finding of scope
  `plan` stops a step at once (no fix can answer it), and so does an agent call
  that did not complete (`failure` is `agent_<outcome>`). These are results, and
  `decide` sends the run back to the plan. A malformed finding, a failed
  activity and a review call that did not complete end the run. With `rework` the
  stage builds the rework step of section 4 and not the plan.
- **Review.** Each lens (`correctness`, `coverage`, `risk`) is a child run of
  `centurion-agent-call@1` with the `agent.run` grant. The prompt carries the
  snapshot: the files, and the diff, which the snapshot cuts at 32 KiB, and says
  so and to Read the files. A lens that did not complete (blocked, schema not
  met, timed out) fails the stage `review_incomplete`: a verdict that did not see
  the change must not pass it. The verdict's actor is
  `centurion-delivery-review@1`.
- **Cost.** A stage returns `cost_usd`, the sum of the recorded `cost_usd` of its
  calls, from `wf.agent`'s reply and `wf.parallel`'s `costs`, so the conductor's
  spend replays.
#### The conductor

Built (step e4). `centurion-delivery-conductor@1`
(`plugins/centurion/delivery/conductor`) is the root run. It is started only
through `centurion delivery start` (section 2), reads its input with
`delivery.conductor_input` (an input outside its bounds ends the run with
`invalid_input` before any stage starts) and holds the union of the stages'
grants: `agent.run` (models, efforts, the tools Read, Grep, Glob, Edit and Write,
the per-call ceiling), `process.exec` in the root-run form (git and the check
programs), `workspace.changes` and `store.put` limited to the record `plan`
(ADR-0093).

**Recording the plan.** The plan is Centurion's data, so Centurion's store is its
record ([ADR-0093](0093-centurions-store-and-the-plan-table.md), proposed). After
the plan stage returns and `validate_plan` passes, `make_plan` calls
`centurion.store@1` with the activity key `plan-r<revision>.store` and the input
`{record = "plan", key = tostring(revision), value = delivery.store_plan(plan)}`.
The write commits before the activity completes, is a no-op when the same
revision is written again, and is refused as `record_conflict` when a different
plan comes under the same key. A store that cannot be opened (a disabled store,
a missing grant) ends the run with `store_unavailable`. Both codes come after
the plan call spent. The plan also remains in the plan stage's result, in the
store activity's input and in the call's effect-log input; these are by-products
and nothing in Centurion reads them. Every `plan` gate adds the line `Recorded as
plan revision R of run <run id>: centurion plan show <run id> --revision R`, with
the run identifier taken from the store's result.

**Input.** `prompt`, `shape` (`{name, instructions, template}`: only a shape that
needs no interview, the shape and the prompt together at most 40 KiB),
`spec_path`, `branch`, `acceptance_checks` (1 to 8 `{name, argv}` the person
supplies, each `argv[1]` a bare name from `check_programs`, never `git`),
`check_programs`, `budget_usd` and `max_call_usd`; optionally `repository_note`,
`max_rounds` (1 to 5, default 2), `fix_rounds` (0 to 3, default 1),
`attempt_budget` (at most 4096, the attempts the run counts itself against),
`lenses` (default all three), `block_on_major`, `model`, `effort`,
`review_model`, `review_effort` and `deadline_ms`.

**Flow.**

0. The branch is free. A rejected or failed run leaves its branch, and a new
   run on the same name used to learn it only at `commit.spec`, after the spec
   stage had made a paid call. No worktree exists before the first agent call, so
   neither `centurion.check@1` (a root-run worktree is `worktree_missing` then)
   nor the git of `centurion.commit@1` can ask. The first call of the run is
   therefore `centurion.workspace@1` with `{"label": "branch free", "branch": B}`:
   `workspace.changes` takes an optional plain `branch` (the rule of
   `centurion.commit@1`'s `branch`) and, when it is given, answers
   `{"branch_exists": bool}` from `git for-each-ref refs/heads/<B>` in the granted
   repository, with the snapshot's explicit environment, hooks and fsmonitor off, and
   no worktree. A true answer ends the run with `branch_exists`, a failed read with
   `branch_unreadable`; nothing was spent in either case. This extends the input of
   ADR-0089 section 7, whose result schema gains `branch_exists`; a call without
   a branch is unchanged. The read is one attempt, the fourth of the conductor's
   own that the spec stage's bound already holds. It is a check, not a lock: a
   branch made after it still fails the commit.
1. spec: the spec stage writes the file; `wf.changes`; the `spec` gate, whose
   text names every changed path before its diff (section 3: at most 64 paths of
   100 bytes; more ends the run with `too_many_paths` or `path_not_listable`
   before the gate). Approve commits it with `centurion.commit@1` (step key
   `<branch>/spec`); reject ends the run with `spec_rejected`.
2. plan: the plan stage returns a validated plan (a malformed one ends the run
   with `invalid_plan`; its worst case must fit the attempts left after the
   stage and the decide stage); the conductor records the validated revision in
   Centurion's store through `centurion.store@1` (a store that cannot be written ends
   the run with `store_unavailable`, a different plan under the same revision with
   `record_conflict`); `wf.changes`; the `plan` gate (a digest of at most 12 KiB
   and the line naming the run and revision to read with `centurion plan show`).
   Reject ends the run with `plan_rejected`. The plan is not committed to the
   branch.
3. rounds: build, then the acceptance checks on the whole tree (one
   `centurion.check@1` call each), then review, then decide. The review is
   skipped when the build did not complete or a step failed after its fix
   passes, and the verdict is then the conductor's own (`centurion-delivery-conductor@1`,
   no findings). `decide` returns:
   - `done`: the `pr` gate with the verdict `done`.
   - `rework_build`: the next round builds the rework step (section 4) from the
     findings and the failing acceptance checks.
   - `rework_plan`: back to the plan stage with the findings (a failed step becomes
     a plan-scope finding) and through the `plan` gate again; the plan revision
     numbers the step keys, so a re-plan never repeats a key.
   - `escalate`: the `escalate` gate. Approve goes to the `pr` gate with the
     verdict `escalated`; the pull-request body starts with the failing checks,
     the failed steps and the open blocking findings. Reject ends the run with
     `escalation_rejected`. The gate names every changed path before its diff;
     a worktree whose paths it cannot name ends the run with `too_many_paths` or
     `path_not_listable` (section 3), which is also how a build whose commits
     together pass 64 paths ends; a build commit that drops a path an earlier
     commit changed, or uncommitted work that undoes a committed path, ends it
     with `path_dropped`.
   A build or review stage that did not complete, and a `decide` stage that did
   not, escalate; a spec or plan stage that did not complete ends the run with the
   stage's own code.
4. `pr`: `wf.changes`, then the gate shows the branch, its head and the title and
   body of `delivery.render_pr`, which names every changed path (the same limit). The
   title is the first line of the prompt in at most 72 bytes, cut between words by
   `delivery.cut_words` (never in the middle of a word or of a UTF-8 character; one word
   that nothing breaks is cut at 72). Approve completes the run with `{actor, verdict,
   branch, head, pr_title, pr_body, rounds, plan_revisions, spend_usd, reason?,
   files}`; reject ends it with `pr_rejected`. The workflow never fetches or
   pushes, and the effect log of every test shows no git call but
   `centurion.commit@1`'s fixed argv.

**Bounds, before each stage.** The conductor compares what is left with the
stage's worst case (`delivery.stage_bounds`) and goes to the `escalate` gate when
the stage might not fit, so an engine limit never ends the run first.

| Bound | Counted as | Worst case of a stage |
|---|---|---|
| Spend | The recorded `cost_usd` each stage returns, so replay repeats it; a stage that failed counts its worst case | Its calls at `max_call_usd` (build: `2 * (1 + fix_rounds)` per step; review: one per lens) |
| Attempts | The worst case of every stage that ran, against `attempt_budget`, with `delivery.PATH_READ_ATTEMPTS` (2) always held back | `delivery.step_attempts` per step and `delivery.CONDUCTOR_ATTEMPTS` (4) for the conductor's own snapshots and commit around each stage |
| Child runs | One per stage and one per lens, against the engine's fixed ceiling of 64 over the tree's life ([engine ADR-0015](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0015-child-workflows-and-fan-out.md)) | build 1, review `1 + lenses`, decide 1, spec 1, plan 1 |

The worst case of spend is pessimistic on purpose: a build of two steps with one fix
round is eight calls, 4 USD at 0.5 USD a call, so a small budget escalates before
the build. The fix is a lower `max_call_usd`, not a higher budget. The attempt count
reserves each stage's worst case and never gives it back, so a run that rarely
needs its fix passes escalates earlier than the engine would fail it.

The plan stage's bound also holds the store write: each plan revision's
`centurion.store@1` call is one attempt (`STORE_ATTEMPTS = 1`) inside
`stage_bounds('plan')`, reserved for every revision and never given back, and the
plan's `attempts_left` accounts for it. The write costs no USD.

The two reads that name the committed paths (section 3), one before the escalate
gate and one before the `pr` gate, are attempts too, and they come after the last
stage's reservation. A run escalates and then presents at most once, so two
attempts are held back from every stage: a stage does not start when its worst
case plus the attempts used plus 2 is over `attempt_budget`, and the plan's
`attempts_left` is lowered by 2. The reads therefore never pass the budget, and a
run whose budget leaves no room escalates by name before the stage that would
take it (for example "the decide stage needs up to 4 attempts with 43 used and 2
held for reading the committed paths, over the 47 the run may use").

> **Amended, if accepted:** [ADR-0094](0094-gates-answers-and-steering-in-the-store.md) (proposed) section 8 makes every gate an attempt
> cost: the store calls of `wf.gate` reserve 4 attempts a gate (`GATE_ATTEMPTS`). The spec and plan stages include the gate that
> follows them in their bounds (5 + 4 and 6 + 4), and the escalate and pr gates are held back from every stage with the two reads,
> 10 attempts in all (`HELD_ATTEMPTS`), so the message reads "with 52 used and 10 held for the escalate and pr gates and the reads of
> the committed paths". The steering drain before the spec, plan, build, review and decide stages adds 2 to each of their bounds
> (`STEER_ATTEMPTS`), so that round reserves 66 and the message reads "with 60 used" (ADR-0094 section 8).
>
> **Amended, if accepted:** [ADR-0096](0096-delivery-records-in-the-store.md) (proposed) adds one attempt for each review and decision
> record (the review and decide stages' bounds, 11 and 7) and holds back two more for the last stretch (`RECORD_ATTEMPTS`,
> `HELD_ATTEMPTS` 12), and one for the record of the request that opens the run (the spec stage's bound, 12), so that round reserves
> 69 and the message reads "with 62 used and 12 held for the escalate and pr gates, their records and the reads of the committed
> paths".

**Steering** is drained before each stage (spec, plan, build, review, decide) and
the last four notes, each cut to 1000 bytes and cleaned, go into the stage's input as
`notes`. Signals reach the root run only, so a note is not read between the steps of
a build (a gap against PRD R59).

**Replay.** `workflow.complete` does not end the evaluation, so every way out of the
chain is a returned result table and the script completes with it; `wf.fail` does
not return. A function that called `workflow.complete` in the middle of the script
would fall through to the code after it.

### 6. Bounds and the security model

- Narrowing a child's grants drops capabilities but not limits ([engine ADR-0030](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0030-capabilities-and-grants-on-the-run.md)).
  A read-only review and git only through `centurion.commit@1` are rules of
  reviewed Lua, not of the engine.
- Checks run code the agent wrote, on the host, as Centurion's user, with the
  network on. This is not a sandbox. "Never pushes" holds for the workflow's own
  code only.
- The root-run grant does not widen what a command can reach: it replaces a
  path the bundle author typed with a path the host derived and checked.
- Anything an agent writes, a secret included, is recorded verbatim by
  `workspace.changes` and in agent output (ADR-0089).

### 7. Facts from the dogfood runs

Two sessions ran the chain with a live Claude Code. The first is below; the second
follows it under "The second dogfood run".

#### The first dogfood run

The run (2026-12-09, step e5) used the debug build of the step e4 commit, a
scratch `git clone --local` of the branch with its `origin` removed, its own
scratch database and `CENTURION_WORKTREES`, an explicit `CENTURION_CLAUDE`
(Claude Code 2.1.340), `centurion serve` on the scratch database and
`centurion delivery start` through the daemon. Four runs were made. Only the
last reached the `pr` gate; the first three each ended on a defect or a bound,
and each is a fact below. No run pushed, and no ref landed in the shared
centurion clone.

**The task.** A delivery-troubleshooting reference for the delivery chain: a new
file `plugins/centurion/skills/author-workflow/references/delivery-troubleshooting.md`
(the failure codes with cause and remedy, what an escalation is, how to read a
run) and one bullet in the skill's reference list. It does not overlap the
quickstart that step e4 wrote (`delivery-chain.md`). Shape: Forma `lightweight`,
as input text. Acceptance checks, all `sh -c`: the file exists with 1500 to
12000 bytes; the nine end codes appear; its relative links resolve; no
placeholder text; the skill links it. No C++ build and no submodule.

**Settings.** `budget_usd` 3.5; `max_call_usd` 0.5 (runs 1 and 2) and 0.4 (runs 3
and 4); `max_rounds` 2 and `fix_rounds` 1 (the defaults); two lenses
(`correctness`, `coverage`); `model` sonnet at `low` for the spec, the plan and
the build; `review_model` haiku at `low` (runs 1 to 3) and sonnet at `low` (run 4).

| Run | Reached | Ended | Recorded spend | Why |
|---|---|---|---|---|
| 1 | the snapshot before the `spec` gate | `lua_runtime_error` | none (the spec stage used 0.1243) | `delivery.clean_text` ran out of the instruction budget; cut first and cleaned in one pass since (section 4) |
| 2 | the `pr` gate, verdict `escalated` | cancelled by the session at the `pr` gate | 0.1639 | The build's worst case, 4 USD, did not fit the 3.5 USD budget |
| 3 | the `pr` gate, verdict `escalated` | cancelled by the session at the `pr` gate | 3.3433 | The haiku step review was `blocked` (a denied tool, below) |
| 4 | the `pr` gate, verdict `done` | left at the `pr` gate for the owner | 0.5659 | Round 1 passed with no fix pass |

Run 1 used a conductor with the unmodified bundle, and failed. Runs 2 to 4 used a
scratch copy of the conductor whose `ask` cleans the gate text with
`regex.gsub` instead of `delivery.clean_text`; nothing else differs from the
tracked bundle, and the tracked bundle is unchanged by this step.

**Run 4 in detail.** The spec stage took 32 s, the plan stage 13 s, the build 55 s,
the review 15 s and decide under a second. The plan had two steps: write the
reference, add the bullet. Each step passed its checks and its read-only step
review at the first pass, so no fix pass ran. The three step checks and five
acceptance checks passed. The review (two sonnet lenses) found no blocking
finding: its notes said the checks are structural, and that a claim about
`centurion run watch` has no source in the files the task allowed. The result
was `verdict: done`, `rounds: 1`, `head 64fc9b0f`, three commits on the branch
`docs/delivery-troubleshooting` in the scratch clone (the specification, the
reference with 64 lines, the bullet) and a pull-request body listing the checks,
the steps with their commits, the review and the three changed files. The
`Centurion-Step` trailers, the author `Centurion <centurion@centurion.invalid>`
and the absence of a `Signed-off-by` line are as section 3 says. The reference
was read by the session: its table and sections match the sources, and the page
says that `centurion run watch` follows the run until it ends, which none of
the files the task named states (the command exists; ADR-0089 says only that it
shows a waiting gate). The branch is the owner's to read; it is in the scratch
clone and is not pushed.

**The real cost, from `run effects`.** Fifteen live calls over the four runs, 1.12
USD in all and at most 0.1243 USD a call (the spec stage of run 1). In run 4 the
eight calls were: spec 0.1225, plan 0.0459, build 0.1031 and 0.1117 (the two
edits) and 0.0182 and 0.0333 (the two step reviews), review 0.0564 and 0.0746.
The total, 0.5657 USD, equals the 0.5659 USD the conductor recorded; the other
live spend was runs 1 to 3 (0.554 USD). A call used 2 to 11 turns. The ceiling
a call may spend, 0.4 or 0.5 USD, was three to twenty times what a call used.

**Gate decisions.** The session answered every gate except the last, as
`centurion gate approve` with a note, after reading the gate's text and the
snapshot of the worktree. It was an agent session working for the owner (open
point 6), not the owner: the go-ahead relayed to the session covered the live
run and its budget and did not say in terms which session may answer which gate,
so this is for the owner to confirm or undo. The decisions, all approvals:

| Run | Gate | Decision | Basis |
|---|---|---|---|
| 2 | `spec`, `plan` | approve | Specification and a two-step plan read; in scope |
| 2 | `escalate` | approve | To read the `pr` text of an escalated run; the `pr` gate was not answered and the run was cancelled |
| 3 | `spec`, `plan` | approve | Read; in scope |
| 3 | `escalate` | approve | As run 2 |
| 4 | `spec`, `plan` | approve | Read; in scope |
| 4 | `pr` | not answered | The session stops at the `pr` gate. The run waits for the owner |

Run 1 ended before its gate. No gate was rejected and no steering note was sent.

The first commit of runs 2 to 4 also changed `CLAUDE.md` from a symlink to a plain
file, which no gate showed. The worktree now keeps symlinks as symlinks and the
commit refuses a type change (section 3).

**What failed or surprised.**

1. **A denied tool turns the whole call `blocked`** (run 3). The haiku step
   review, a read-only call with `Read`, `Grep` and `Glob`, was denied one `Grep`
   use and still returned an answer, but ADR-0085's rule that `blocked` beats
   every other outcome made the call fail and the build stage with it
   (`agent_blocked`). The conductor escalated, correctly; the work had passed
   its checks and was in the worktree but not committed, so the branch the `pr`
   gate presented lacked it, and the pull-request text said "nothing recorded as
   failing". Run 4 used sonnet for the review and was denied nothing. Why the
   `Grep` was denied is not known: the recording (`.cast`) of a headless call is
   empty. Whether a lone denial of a read tool should fail a review, and whether
   an escalation should commit or say that the worktree holds uncommitted work,
   are for the owner.
2. **Escalation before the engine limit works, and is pessimistic** (run 2).
   After 0.1639 USD spent the conductor refused a build of two steps that
   might cost 8 calls at 0.5 USD and went to the `escalate` gate before any
   engine limit. Run 3 recorded 3.3433 USD for a build that spent 0.12 USD,
   because a failed stage counts its worst case (section 5, bounds). Both are as
   designed and are open point 11.
3. **The escalated pull-request text is thin before a build.** With no round
   run, "Acceptance checks" and "Steps" are empty headings and the failing list
   says "nothing recorded as failing".

**Defaults.** `max_rounds` stays 2 and `fix_rounds` stays 1. Run 4 needed one
round and no fix pass, which does not argue for more of either, and no run
needed a second round, so there is no evidence to cut `max_rounds`. A fix
pass is where the chain recovers from a failing check, and no live run failed
a check, so there is no evidence for cutting `fix_rounds` either. What the runs
settle is the budget arithmetic: the build reserves `2 * (1 + fix_rounds)`
calls a step at `max_call_usd`, so at the defaults a two-step plan needs
`budget_usd >= 8 * max_call_usd` plus what the spec and the plan used (about
0.16 USD here). 3.5 USD fits at a ceiling of 0.4 USD and not at 0.5 USD.
The author reference says so. A plan the budget cannot hold escalates before
the build, which is the safe failure, so the defaults are kept.

#### The second dogfood run

The second session (2026-12-09) used the debug build of `1420df87`, the commit that
recorded the first run, and so none of the repairs that followed it. Its
conductor was the scratch copy of the first dogfood's runs 2 to 4 (the gate text
cleaned with `regex.gsub`). It ran in a scratch `git clone --local` with its `origin`
removed, its own scratch database and `centurion serve`. Four runs, fifteen live
calls, 0.9282 USD. With the first dogfood's 1.12 USD the live spend of piece e is
about 2.05 USD of its 5 USD. The scratch clone and its branches are for deletion
and were never pushed.

**The task.** The check example of the authoring plugin grants the interpreter
`/bin/sh`, which its own validation reference tells a reader not to do. The chain
was asked to grant the narrowest programs instead, to keep the example passing and
to update the two prose pages and the test that copies the example. No C++ build.
Settings: `budget_usd` 3.5 down to 3.3, `max_call_usd` 0.4, 0.27, 0.26 and 0.25,
sonnet at `low` effort for every stage and two lenses (`correctness`, `coverage`).
Three acceptance checks, all `sh -c`: the example grants no shell, it installs
and passes with the prebuilt binary, and the page no longer says `/bin/sh` is
granted. The full record of the answers is the session's `decisions.log`.

| Run | Ended | Spend (USD) | Why |
|---|---|---|---|
| 1 | `plan_rejected` at the `plan` gate | 0.1740 | The plan was sound, but its build reserved 4.8 USD (three steps at 0.4 USD) against 3.5 USD, so it would have escalated before the build |
| 2 | `branch_exists` at `commit.spec` | 0.0887 | Run 1 left `fix/check-example-narrow-grant` in the clone, and the restart spent on the spec stage before the commit refused the name |
| 3 | `plan_rejected` at the `plan` gate | 0.1560 | A check of step 2 searched for a text the correct change cannot produce (it grepped `/g"` where the change uses another `sed` delimiter), so the right work would have failed it |
| 4 | completed, verdict `done`, 1 round | 0.5096 | Three steps, no fix pass, every acceptance check passed, no blocking finding |

Run 4 is `01a259db`: ten calls (the spec, the plan, three edits, three step reviews
and two lenses), 0.0324 to 0.0880 USD each, three commits after the specification,
head `52670f52`, and a pull request text that lists the checks, the steps with
their commits and the changed files. The session read the diff and ran the change
by hand against the vendor test; the C++ test was not compiled. It approved the
three gates of run 4, the last of which only completes the run: nothing was pushed.
Every gate answer of the four runs, the two rejections included, was given by the
session, not the owner (open point 6).

**What failed or surprised, and what happened to each.**

1. **A restart fails after the spec stage has spent** (run 2). Fixed: the
   conductor reads the repository's refs before any agent call and ends the run
   with `branch_exists` (section 5, step 0).
2. **The pull request title was the prompt cut at 72 bytes in the middle of a
   word** (run 4: "The plugin example plugins/centurion/skills/author-workflow/examples/che").
   Fixed: `delivery.cut_words` cuts between words and on a UTF-8 character.
3. **Rejecting the plan gate ends the whole run** (runs 1 and 3: `plan_rejected`).
   Each rejection threw away the spec, its approval and the money spent on both,
   and the person had to restart on a new branch (the cause of run 2). A re-plan
   with the reason as a finding is what the plan stage already does after a
   `rework_plan` verdict (section 5), so the stage can do it; the conductor does
   not offer it at the gate. **Open**, and not fixed here: it changes what a rejected gate
   means (open point 16).
4. **The plan stage does not test its own checks** (runs 3 and 4). A check can be
   impossible to pass (run 3) or already true before the change (run 4: the
   session noted that one check of the plan was vacuous, and approved the plan
   anyway after verifying the rest). The build then either fails a correct step
   and spends its fix passes, or passes a step that did nothing. A plan that proves
   each check against the repository as it is (it must fail now) and against the
   text the step writes would need an execution the plan stage does not have: it
   holds no `process.exec`. **Open** (open point 17).
5. **The symlink type change** (`CLAUDE.md` from a symlink to a plain file, in no
   gate) happened again in the first commit of every run that committed, as the
   build predates the fix. Section 3 is the fix.

**A denied read tool still turns a review `blocked`** (the first dogfood's item 1).
It stays as recorded, and is not a defect of the library or the conductor. The rule
is ADR-0085 section 3, outcome 3: any entry in `permission_denials` makes the
outcome `blocked`, and a `blocked` call returns no `answer` or `structured` value
(only the outcome and the denials). So nothing in the delivery library can use an
answer a denied call also gave, and a retry would repeat the denial that has no
known cause (the recording of a headless call is empty). The conductor's reaction,
to fail the step and escalate, is the safe one. A change would be a change to the
merged ADR-0085, which the owner decides (open point 18). The second dogfood saw no
denial: all its reviews ran as sonnet.

**The history.** Commit `5c83186d` (the module and the stage bundles) left the build
stage's bundle out: the repository's `.gitignore` rule `build/` matched the
directory `plugins/centurion/delivery/build/`, so `bundle.json` and `main.lua` of the
`build` stage were never added. `33c7ca6e` anchored the rule (`/build/`) and added
them, so `5c83186d` alone does not stand: it has no build stage.

**The live recheck.** After the fixes above, the same task ran again on the tracked
conductor, unpatched, in a new scratch clone at `c5482b0d`: four runs, 14 calls,
0.776 USD, which brings piece e's live spend to about 2.83 of its 5 USD. Gate texts
of 5.5 to 8.6 KB, a 5.3 KB steering note and a 5.1 KB reject reason went through;
`CLAUDE.md` stayed a symlink in every commit; every committed path appeared in a
gate's list; a restart on a leftover branch ended with `branch_exists` and spent
nothing. Run 4 completed with verdict `done`. The session again answered every gate
(open point 6). Still open from it:

1. **The pull request title is not a title.** Cut between words it is now the
   prompt's first words ("The plugin example"). A title needs its own source: the
   spec stage, or the person's input.
2. **The escalated `pr` body has empty sections.** `## Acceptance checks` and
   `## Steps` had nothing under them, and the summary was the prompt cut mid-sentence.
3. **`done` can rest on greps alone.** With no build in the checks, the C++ tests the
   change edited were never compiled, and the review still said `done` (a case of
   open point 17).
4. **The documented start clashes with a running daemon.** `delivery start --local`
   is refused while `centurion serve` holds the database; without `--local` it works
   (the README and the reference now say so).

## Alternatives considered

- **A `{"per_run": true}` object with no repository.** Nothing would tie the
  worktree to the repository the bundle's author reviewed, so a path planted at
  the worktree location would run commands. The repository key and the
  common-directory comparison close that.
- **Run `git rev-parse` in the capability.** It is what the other two
  capabilities do. It needs a git path in the options, a second child process
  per call and a scrubbed environment. Reading three small files gives the same
  comparison and keeps `process.exec`'s only child the granted command.
- **Create the worktree from `process.exec`.** The agent activity owns the
  worktree's life under a lock beside it. A second creator would race it.
- **Let the string form carry `{run}` placeholders.** A path built from text is
  a second way to name a directory. The closed object has one meaning.

## Consequences

- A bundle can run `centurion.check@1` in the worktree its agent edited, in every
  runtime that evaluates runs, and a replayed run finds the same directory.
- A check before the run's first agent call fails `worktree_missing`; a bundle
  that wants to check first makes the worktree with an agent call.
- A repository whose worktrees are laid out differently from `git worktree add`
  (for example with relative paths in the `.git` file, which are resolved against
  the work tree) is accepted when the files agree; a layout git adds later may be
  refused until the comparison is extended.
- The first call of the grant reads three files under the repository's `.git`.

## Open points

For the owner to decide before this ADR is accepted:

1. The per-start profile values of section 2.
2. Whether a `major` finding blocks (default: only `blocking`).
3. Whether the spec and the plan are committed to the branch.
4. The DCO sign-off: the chain commits without `-s` (section 3), so a repository
   that requires one needs it added by the person who pushes.
5. `HOME` for checks: the host's, or a scratch one.
6. Whether a session may approve gates during the dogfood run. The first run's
   session did, as section 7 records, reading the go-ahead for the live run as
   covering it; the owner confirms or undoes that.
7. The three review lenses and their wording, the rule that a lens that does not
   complete fails the review (and so escalates), and the rework step (one step
   that runs the plan's checks) in place of a re-run of the plan's steps.
8. That spec also holds `workspace.changes` (section 5).
9. The acceptance checks are `{name, argv}` and the person's alone (1 to 8,
   required): a chain with nothing the person can run has no `done` to give.
10. Approving the `spec` gate commits everything the worktree holds then
    (`git add -A`), not only the spec file; the gate shows the file list.
11. The worst cases of spend and attempts are pessimistic and are never given back
    (section 5, bounds): a small budget escalates before a build that would have
    fit. The alternative is a stage that stops itself, which needs the remaining
    budget passed into each stage.
12. A rejected `pr` gate fails the run (`pr_rejected`) and leaves the branch;
    the alternative is a completed run with a `rejected` verdict.
13. The review is skipped when a step failed after its fix passes, and the
    conductor gives the verdict itself. The alternative is a review of a build
    that is known to be incomplete.
14. Whether the agent worktree may hold tracked symlinks. Dropping
    `core.symlinks=false` (section 3) fixes the type change and the unseen commit,
    but a tracked link that points outside the worktree can now be followed by the
    agent's tools. ADR-0085 turned symlinks off without a recorded reason; the
    alternative is to keep them off and persist the setting in the worktree's
    configuration, which makes a file written over a link stage as a link whose
    target is the file's whole content.
15. The gates name at most 64 changed paths of 100 bytes (section 3), a limit set
    by what fits in one gate text of 15,000 bytes; a larger change ends the run
    and the branch keeps what was committed. The alternative is a paged list
    (several gates, or a file the person opens), since the engine's 16 KiB
    interaction prompt holds no more in one text. A commit that would remove or
    revert a path an earlier chain commit changed is refused (`path_dropped`), so
    a fix step cannot delete a file an earlier step added; the alternative is to
    list the union of the paths of every commit (from the history) at the `pr`
    gate and in the pull request body, which needs a read the conductor has no
    activity for today.
16. Rejecting the `plan` gate ends the run (`plan_rejected`) and throws away the
    specification and the spend. The alternative is a re-plan: the rejection's
    reason becomes a plan-scope finding, the plan stage runs again and the gate is
    asked again, for at most `max_rounds` plan revisions. The second dogfood hit this
    twice (section 7).
17. The plan stage does not test its own checks, so a check can be impossible to
    pass, or already true before the change (section 7). The alternatives are a
    read-only `process.exec` for the plan stage, to run each check before and after,
    or a deterministic step in the conductor that runs each plan check on the
    unchanged tree and refuses a plan whose check already passes.
18. A denied read tool turns a whole call `blocked` and drops its answer (ADR-0085
    section 3, outcome 3). Whether the denial of a read-only tool in a review should
    fail it is a decision about the merged ADR-0085, not about the delivery chain,
    which treats `blocked` as a failed step (section 7).
19. The object form of the `process.exec` worktree grant (section 1) is accepted by
    `process.exec` version 1, which ADR-0087 said refuses it, and the limits digest
    does not change. The alternative is `process.exec` version 2 for the new form,
    so a version 1 grant keeps meaning exactly what ADR-0087 accepted.
20. The pull request body and the review still take `plan_summary` from the
    conductor's state, not from the store (ADR-0093 open point 6).
21. Closed by [ADR-0096](0096-delivery-records-in-the-store.md) (proposed), if accepted. The plan's record moved to
    Centurion's store (section 5, [ADR-0093](0093-centurions-store-and-the-plan-table.md)).
    Steering notes and gate answers move there by [ADR-0094](0094-gates-answers-and-steering-in-the-store.md) (proposed), the workspace
    snapshot by [ADR-0095](0095-workspace-snapshots-in-the-store.md) (proposed), and the pull request text, review findings and
    verdicts and decide decisions by [ADR-0096](0096-delivery-records-in-the-store.md) (proposed). The build stage's
    step-review findings and fix passes stay a by-product (ADR-0096 open point 2).
