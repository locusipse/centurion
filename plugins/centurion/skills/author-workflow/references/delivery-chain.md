# The delivery chain

The delivery chain turns a task into a branch of reviewed commits and a pull-request text, with a person at four gates.
It is seven installed bundles, in the plugin's [`delivery/`](../../../delivery/README.md) directory: the conductor (the root run)
and the stages spec, plan, build, review, decide and revise (the last answers a person's comments on the spec). The workflow
never pushes unless it was installed to ([publish the pull request](#publish-the-pull-request)): its last gate presents
the branch and the text, and a person pushes.

## Install it

The manifests hold three placeholders: the repository's `realpath` (it must hold a `.git`), the absolute path of `git`
and one absolute path for each program a check may run. One command fills them in and installs the seven delivery
bundles (the conductor and six stages) with `centurion-agent-call@2` ([`library/agent-call`](../library/agent-call/bundle.json), which the review
stage needs) into the database:

```sh
centurion --database "$db" delivery install --repository /path/to/repo [--git PATH] [--check PROGRAM ...]
```

`--git` defaults to `git` on `PATH`; `--check`, repeatable, defaults to `/bin/sh` and `/usr/bin/make` (a check names a
program by its basename, and never git). It reads the bundles from the installed plugin
(`<home>/share/centurion/plugins/centurion`, found from the real path of the `centurion` executable), or from
`--from DIR` for another plugin directory, such as `plugins/centurion` in a checkout. One database holds one
repository's chain: an install for a second repository fails, naming the installed bundles. The
[install guide](../../../delivery/README.md#install-it) has the details. Then check what is installed:

```sh
centurion --database "$db" bundle list
```

The manifests allow the models `haiku` and `sonnet`, the efforts `low` and `medium`, 0.5 USD and 15 minutes a call.
Change them to what the person allows before installing: a bundle's grant is the most a run may use.

### Publish the pull request

By default the chain ends at the `pr` gate and a person pushes the branch and opens the pull request. Install it with a
remote and a base and the same gate pushes and opens a draft pull request:

```sh
centurion --database "$db" delivery install --repository /path/to/repo \
  --publish-url git@github.com:owner/name.git --base main [--gh PATH] [--branch-prefix centurion/]
```

`--publish-url` is the GitHub address of the repository's remote (`git@github.com:o/n`, `https://github.com/o/n` or
`ssh://git@github.com/o/n`, with or without `.git`) and `--base` the branch the pull request targets; they go together.
`--gh` defaults to `gh` on `PATH` and `--branch-prefix` to `centurion/`, which the run's `--input` branch must start with.
The conductor then holds a `git.publish` grant for that one remote, and the `pr` gate changes:

- The gate shows the text the host rendered (repository, base, branch, head, commits, every changed path, title and body)
  and the store refuses a gate that does not hold it.
- Approving takes the action `publish`, which the owner holds and a workflow cannot be granted. Rejecting needs only
  `gate.answer`.
- An approval pushes the approved head commit to a new branch, never with a force, and opens a draft pull request. The
  run's result gains `pull_request` with `{pr_number, url, head, branch, outcome}`. The pull request text has `@` followed by
  a zero-width space where it would name someone.
- The attempts the run holds back grow by the six the two publish calls use.

An install with `--publish-url` and one without are different manifests: a database holds one of them. The
[publish guide](../../../../../docs/guides/publish-a-draft-pull-request.md) has the checks and the refusals.

## Start it

Always with `centurion delivery start`, which gives the run a 24-hour deadline and 4096 attempts instead of the
30-minute, 16-attempt default of `run start`. A wait at a gate counts against the deadline. The conductor's input is read
by `delivery.conductor_input` and refused whole when anything is outside its bounds:

```json
{
  "prompt": "Add a --version flag to the tool.",
  "shape": { "name": "lightweight", "instructions": "One short document.", "template": "# Spec\n" },
  "spec_path": "docs/specs/version-flag.md",
  "branch": "feat/version-flag",
  "acceptance_checks": [ { "name": "tests", "argv": ["make", "test"] } ],
  "check_programs": ["make", "sh"],
  "budget_usd": 3.5,
  "max_call_usd": 0.3,
  "max_rounds": 2,
  "fix_rounds": 1,
  "max_revisions": 3
}
```

- `acceptance_checks` (1 to 8, required) are the person's: a bare program name from `check_programs`, never `git`. Only
  they and the review decide `done`.
- The example's `budget_usd` 3.5 and `max_call_usd` 0.3 fit a plan of up to two steps by the sizing rule below (8 calls at 0.3
  USD is 2.4 USD, plus about 0.2 USD for the spec and plan stages). At a `max_call_usd` of 0.5 the same two steps would
  reserve 4 USD, and the conductor would escalate before the build.
- `max_revisions` (0 to 8, default 3) is how many times a person may send comments at the `spec` gate (see [Comment on the
  spec](#comment-on-the-spec)). At 0 the gate offers no revision and records no spec version.
- `shape` is the Forma shape's text (its name, its instructions and its template), in the input. Use only a shape that
  needs no interview: nobody can answer the model's questions.
- `budget_usd` and `max_call_usd` bound the spend. Before each stage the conductor compares the recorded spend plus the
  stage's worst case (every call at `max_call_usd`) with the budget, the attempts it may use (`attempt_budget`) and the
  engine's 64 child runs. A stage that might not fit goes to the `escalate` gate first. The worst case is pessimistic:
  lower `max_call_usd` if a stage escalates for a budget it would not have spent.
- `max_call_usd` is at most 0.5, the per-call limit of every delivery bundle's agent grant: a higher value ends the run at
  once, before any stage, naming the limit.
- Size the budget from the build: at the default `fix_rounds` of 1 a step reserves 4 calls, so a plan of `n` steps needs
  `budget_usd` of about `4 * n * max_call_usd`, plus what the spec and plan stages use. The first live run spent 0.02 to 0.12 USD a call with sonnet at `low` effort, a two-step plan with no fix pass spent 0.57 USD
  in all, and a ceiling of 0.4 USD fit a two-step plan in 3.5 USD where 0.5 USD escalated before the build.
- Size `attempt_budget` only if you lower it from its default of 4096. The store calls count: 4 for each gate, 2 for each
  steering drain, 1 for the request, each review, decision and plan or pull request record, on top of the stages' calls and
  the 12 attempts held back for the escalate and pr gates. The example's two-step plan (one check a step, one fix round, three
  lenses) reserves about 12 for the spec stage, 12 for the plan, and 26, 1, 11 and 7 for the build, acceptance, review and decide
  of a round: about 130 in all for two rounds. Below that the conductor escalates before a stage it cannot fit.

## The gates

| Gate | Shown | Approve | Reject |
|---|---|---|---|
| `spec` | The summary and the snapshot (`wf.changes`) after the spec stage: every changed path by name, then the diff; the recorded version (its blob and line count); while revisions are left, the gate's row in the store also lists the answer `revise` (no line of the summary says so) | Commits the specification on the branch | Ends the run (`spec_rejected`) |
| `plan` | A digest of the plan, at most 12 KiB, and the line `Recorded as plan revision R of run RUN: centurion plan show RUN --revision R`; again after every re-plan | Starts the build | Ends the run (`plan_rejected`) |
| `escalate` | Why the chain stopped, what failed, then every changed path by name and the diff | Goes to `pr` with the verdict `escalated` | Ends the run (`escalation_rejected`) |
| `pr` | The branch, its head and the pull request title and body, which name every changed path; with `--publish-url`, the text the host rendered | Completes the run; with `--publish-url`, first pushes the branch and opens the draft pull request (needs the action `publish`) | Ends the run (`pr_rejected`) |

```sh
centurion gate list RUN
centurion gate approve RUN --gate spec
centurion gate reject RUN --gate plan --reason "too many steps"
centurion steer RUN "keep each step to one file"    # read before the next stage, passed to it as notes
centurion serve                                      # continues a local run after each gate
```

The commands go through `centuriond` by default (`--daemon auto`): the one that serves the database, or one they start on demand, which retires after five idle minutes. `gate approve|reject`, `steer`, `annotate send`, `spec ready` and `actor` are its operations `centurion.*`, which check your actor's grant and record it. `--local` (or `--daemon never`) runs the same handler in this process and is refused while a daemon holds the database, as a `--local` start is.

## Comment on the spec

While the `spec` gate waits, a person can comment on the lines of the specification and have each comment answered. The gate is opened with `wf.gate("spec", summary, {revise = true})`, which records the gate in Centurion's store
with `revise` among the answers it takes (no line is added to the summary, and no code reads its text); the conductor has recorded the specification as version 1 (the git blob
id of its bytes) through the `store.document` capability, which its manifest grants and which writes the version to Centurion's
store; the gate's text names the root run, the one `centurion annotate` takes.

```sh
centurion annotate show RUN                                   # the latest version, numbered
centurion annotate add RUN --lines 12-14 --kind replace --text "State the limit." --with "At most 64 comments."
centurion annotate add RUN --lines 20 --kind remark --text "Why this order?"
centurion annotate list RUN
centurion annotate send RUN                                   # one batch, and the gate is answered `revise`
centurion spec ready RUN                                      # or: the latest version is ready; the gate still waits
```

`send` and `spec ready` are `centuriond`'s operations `centurion.spec.send` and `centurion.spec.ready`, through `centuriond` by default, or with `--local` the same
handler in this process: the caller's actor must hold `comment` or `ready`, and the store records who acted under which grant.
A ready verdict on the current version is signalled to the conductor (`spec.ready`, ids only) and closes that version to
comments at once (`send` is refused `version_ready`); the gate still waits for approve or reject. The conductor drains the
verdicts before each spec gate and asks a version marked ready without `revise`, naming the verdict. A verdict on an older version
is recorded and sends nothing. The versions the conductor records name its workflow actor (`revise_loop`).

What `send` checks first is the CLI's: it checks that a pending gate is one the store records as taking `revise`, and that the store holds the gate's conductor's
latest version with the drafts' blob (`no_version` when it holds none, as when `CENTURION_STORE` names another file; `stale_version`
when the drafts are on an older one), then stores the batch, bound to the gate's row by `gate_run_id` and `gate_key`, and answers the gate with its id. A rerun after an
interruption decides from the store what became of the send (`unsettled` while the run has not recorded the gate's outcome: nothing
is sent, the drafts stay, and the command exits 0, to be run again once the run continues). What the conductor does after it is
the loop:

1. It reads the stored batch the answer names (`wf.spec_batch`; the store checks that its id is the digest of its content), then
   validates it against the recorded version and this gate's key, the `answer.key` that `wf.gate` returns (`delivery.validate_batch`: ranges, quotes, sizes). A batch that is not
   in the store for this run, or is on another version or gate (`batch_missing`, `stale_version`, `invalid_batch`), asks the gate
   again with the reason; the fourth refusal in a row ends the run with that code.
2. The `centurion-delivery-revise@1` child runs with `agent.run` and nothing else. Its prompt carries `[stage:revise]` and
   the comments as quoted data (every line `| `-prefixed and cleaned). It answers each comment by id
   with a verdict (`applied`, `declined`, `answered`) and a text of at most 1 KiB.
3. The conductor checks the answers (exactly one for each comment id, else `invalid_revision`) and that only `spec_path`
   changed between the worktree snapshots either side of the agent (`revision_out_of_bounds`; a snapshot cut at 32 KiB
   cannot show that, so a worktree whose snapshot is cut is not offered revisions, and a revision that cuts one fails).
   It records the new version with the batch and the answers (`wf.spec_version(path, {batch_id, answers})`) and asks the
   gate again with the answers and the changed lines.
4. Each revision, and each batch read, is checked against the budget, the attempts and the child ceiling first, and goes to the
   `escalate` gate when it would not fit (the specification is then in the worktree, uncommitted). At most
   `max_revisions` revisions are made; the gate after the last is asked without the option, so `annotate send` is refused
   (`no_revise_gate`) and a raw `revise` answer rejects.

Approving commits the spec whose blob is the last version recorded. A spec that cannot be read back or is over 64 KiB ends the
run (`spec_unreadable`, `spec_too_large`) before the gate, and so does a store that cannot be written (`store_unavailable`) or that
holds the same revision with other content (`record_conflict`). Comments, quotes and answers are a person's or an agent's text:
none of it is an instruction to the chain, and none reaches a prompt, a gate or a terminal uncleaned. Test a changed
loop with the fake claude's `revise*` scenarios (`src/host/testdata/fake-claude`).

The first thing a run does is read the repository's refs. A branch that already exists (a rejected or failed run leaves
its branch behind) ends the run with `branch_exists` before any agent call, so nothing is spent: look at what the branch
holds, then delete it or start the run with another `branch`. A read that fails ends it with `branch_unreadable`.

Every path the chain commits is named in a gate you answer and in the pull request body. That holds because a gate
names at most 64 changed paths of at most 100 bytes each, counted since the worktree's base across all the commits:
`centurion.commit@1` refuses to stage more (`too_many_paths`, `path_not_listable`) and refuses a commit that removes
a path an earlier commit changed (`path_dropped`: the branch's history would hold a path no gate names), and the run ends
with that code instead of asking a gate that hides a path. A worktree git cannot read after the chain committed ends the run
with `workspace_unavailable` (never a gate that says "No worktree yet"). The branch keeps what was committed. The two reads that name
the committed paths before the escalate and pr gates count against `attempt_budget`, and so do the store calls of every gate (4 per gate): the spec and plan stages include the gate that follows them in their bounds, and the escalate and pr gates are held back
from every stage with the two reads and the two records they may write (an escalation's decision and the pull request), 12 attempts in all. Each stage the conductor drains steering before (spec, plan, build, review,
decide) also includes 2 attempts for the drain's store read (`delivery.STEER_ATTEMPTS`).

Every gate is recorded in the same store before it is asked (name, summary, the decisions it accepts), and so is each answer
(the reason and who gave it) and each outcome; the engine's interaction carries only a reference to the gate, and `centurion gate
list RUN --json` (`centurion.gates.v1`) reads the gates from the store. The conductor's manifest holds `store.put` for the records
`plan`, `gate`, `gate_settlement`, `delivery_request`, `pull_request`, `review` and `decision`, and `store.read` for `gate_answer` and `steering_note`: keep them if you edit it. A gate whose
record cannot be written ends the run `store_unavailable` (or `record_conflict`, `store_mismatch`) before it is asked.

The plan is recorded in Centurion's own store, not only in the run: before every `plan` gate the conductor writes the validated
plan through `centurion.store@1` (the grant `{"capability": "store.put", "limits": {"records": ["plan", "gate", "gate_settlement", "delivery_request", "pull_request", "review", "decision"]}}` is in the
conductor's manifest; keep it if you edit the manifest). Read a revision with `centurion plan show RUN --revision R`
(`--json` for the `centurion.plan.v1` contract). The store is a file beside the engine's database (`CENTURION_STORE`, else
`<database stem>-store.db`), read with no daemon; the plan in the run's history is a by-product that no Centurion reader reads. When the plan
cannot be recorded the run ends before the gate, after the plan stage spent: `store_unavailable` (no grant, no store, a store
that cannot be opened or written, a store written by a newer centurion) or `record_conflict` (other content under the same
revision). The write counts as one attempt of the plan stage's reserve.

The conductor records what it was asked and what it decides in the same store: first the request (the task, the specification path, the branch and the limits, read with `centurion request show RUN [--json]`, `centurion.delivery_request.v1`), then each round's review and its findings after the review stage
(including the verdict it synthesizes when a step failed and no review ran), each round's decision after the decide stage (the action,
the reason, every acceptance check and step outcome, the findings sent back), a decision with the action `escalate` for an escalation
before the decide stage, and the pull request text before the `pr` gate. Read them with `centurion pr show RUN [--writer W] --json`
(`centurion.pull_request.v1`) and `centurion review show RUN [--writer W] [--round N] --json` (`centurion.review.v1`); both read the
store alone, and with more than one conductor run under a root they list the writers and exit 2 until you choose one. Each record is
one attempt (the review stage's bound includes its review's, the decide stage's its decision's; a round whose step failed reserves the synthesized review's attempt itself); a failure ends the run
`store_unavailable` or `record_conflict`. The stages' results and the completion result (`pr_title`, `pr_body`) keep the same
data as by-products of the engine's history: the store is the record, and no Centurion command reads the history copy.

The run ends with one of these codes when it does not complete: `invalid_input`, `branch_exists`, `branch_unreadable`,
`spec_rejected`, `plan_rejected`, `escalation_rejected`, `pr_rejected`, `invalid_plan`, `spec_not_written`,
`spec_unreadable`, `spec_too_large`, `batch_missing`, `stale_version`, `invalid_batch` (the last three after the fourth
refusal in a row), `invalid_revision`, `revision_out_of_bounds`, `store_unavailable`, `record_conflict`, `path_dropped`, `too_many_paths`, `path_not_listable`,
`type_change`, `workspace_unavailable`, or the code of a stage that failed.

The run completes with `{actor, verdict: done | escalated, branch, head, pr_title, pr_body, rounds, plan_revisions,
spend_usd, reason?, files}`. A rejected gate fails the run with its code and the gate's key in the message and no reason: the reason is in the store (`centurion gate list RUN`), and the engine's log lines of the run hold the decision's action and not its reason. Every answer is the person's:
`by_claimed` is the principal that the answering command recorded, a copy and not an authority, and `centurion interaction
answer` can settle a gate too, without a reason.

## What a round does

1. **Build** runs the plan's steps one at a time: an agent edit, the step's checks, a read-only review of the step, up to
   `fix_rounds` fix passes, then one commit through `centurion.commit@1`. A fix pass is fed the first 1 KiB and the last 3 KiB of
   each failing check's output. The step review is told each check's command and exit status and, after a fix pass, what
   that pass addressed. A step that fails is not committed: the `escalate` and `pr` gates, the pull request text
   and the result's `uncommitted` then name its paths apart from what the branch holds (`files`). Every edit is told that its
   file tools work only inside its working directory. An edit blocked by a refused tool use gets a fix pass, within
   `fix_rounds`, told each refused tool, its target and why it was refused; the checks run after that pass.
2. **Acceptance** runs the person's checks on the whole tree.
3. **Review** runs 1 to 3 read-only lenses and merges their findings. It is skipped when a step failed after its fix passes.
4. **Decide** is `delivery.decide`: `done` when every acceptance check passes and no finding blocks; `rework_build` for a
   failing check or a blocking finding about the build (the next round builds one step that addresses it);
   `rework_plan` for a failed step or a blocking finding about the plan (back to the plan stage and its gate); `escalate`
   for anything it cannot read, a stage that did not complete, or a rework in the last round.

## The security model

- A child holds the capabilities of its stage and the limits of the conductor: narrowing drops capabilities and not
  limits. That the review and the plan only read, and that git runs only through `centurion.commit@1` (fixed argv, no
  fetch, push or remote, hooks and fsmonitor off, no sign-off; `git.publish` is the one that pushes, for a chain installed
  to publish) and the cleanup of `centurion.check@1`, are rules of the
  reviewed Lua, not of the engine.
- Every check runs with `remove_new_files`: an untracked file a check writes, such as a test cache, is removed
  before anything is committed or shown at a gate. A file the repository ignores is left alone.
- Checks run code the agent wrote, on the host, as Centurion's user, with the network on and the run's own empty `HOME`, so the operator's keys, git configuration and logins are out of reach. This is not a
  sandbox, and "never pushes" holds for the workflow's own code only, and not at all for a chain installed with
  `--publish-url`, whose one push is the `git.publish` call after a person's approval under the action `publish`.
- The branch and its commits land in the shared repository's refs through the worktree's git common directory. The work
  happens in the run's worktree.
- The agents' output, a secret included, is recorded verbatim in the effect log and the run history. The plan is also in
  Centurion's store, a file of mode 0600 that the engine does not read.
- The chain's gates are approvals: a delegated actor is refused. Gate approval is the owner's: a skill that watches the run relays, and never answers a gate.

## Check a candidate offline

The tests in `src/cmds/centurion/delivery.t.cpp` run the whole chain against the fake `claude`
(`src/host/testdata/fake-claude`): the task's `@fake:<scenario>` token and each stage's `[stage:<name>]` tag select the
answer, and `FAKE_CLAUDE_STATE` names a directory outside the worktree for the counters a scenario keeps. Copy that
shape to check a changed bundle: answer the gates with `centurion gate`, continue the run with `centurion serve` or the
in-process evaluator, and read the effect log (`centurion run effects`) for any git call other than `centurion.commit@1`'s.
[`examples/hold-for-review`](../examples/hold-for-review/main.lua) is one stage of this on its own: an edit,
`wf.changes`, one gate and the steering drain.
