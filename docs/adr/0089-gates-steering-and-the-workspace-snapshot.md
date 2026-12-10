# 0089 — Gates, steering and the recorded workspace snapshot

- Status: proposed
- Date: 2026-12-08
- Author: Claude Code agent, workspace delivery chain piece d
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

Delivery chain piece d
([PRD R71](https://github.com/locusipse/products/blob/main/centurion/prd.md#delivery-chain),
R33) stops a long run for a person and lets a person steer it while it runs.
R71 fixes the shape: a gate is a question the run asks, answered once as an
engine interaction, so an answer settles only the gate it was given for.
Steering reaches the workflow as a signal. The record says who answered.
[Centurion Explorer](https://github.com/locusipse/products/blob/main/centurion-explorer/specs/spec.md)
needs to show a run's workspace (its EX19) and, later, to answer a gate (EX21).

What the engine already offers, and this ADR builds on without changing:

1. `workflow.interact` records one pending interaction and parks the run in
   `waiting_user`, holding no worker and no lease
   ([ADR-0019](0019-durable-workflow-interactions.md)).
   An answer settles that one interaction, by id, only while the run waits on
   it. An interaction that expires ends with a bare `interaction_expired`.
2. `workflow.receive` takes the oldest signal of a name from the run's inbox,
   and with `timeout_ms = 0` returns at once
   ([engine ADR-0022](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0022-signals.md)).
   `run signal` and `runtime::signal` send one.
3. Every outside write carries a request key, and the engine's request ledger
   records the key with the principal
   ([engine ADR-0002](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0002-engine-owned-request-idempotency.md),
   [ADR-0003](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0003-generic-run-ownership.md)).
4. The run deadline is absolute. It is set at start and checked when an
   activity is claimed. Time spent in `waiting_user` counts against it.
5. The engine's own `interaction answer` and `run signal` commands, which the
   Centurion CLI also exposes, write to the database directly and authorize
   only against the run's owners. The engine has no rule that says which
   principal may take which action.

Two facts about the surrounding system limit the design:

- The daemon does not exist yet (`centuriond`). R74 (every action names its
  actor), R75 (separate grants per action, enforced where the action is
  accepted), R76 (every action reaches the run through the daemon) and R77
  (the daemon serves a run's workspace) are unmet. This ADR builds what can
  be built honestly before them and says where it falls short.
- The agent activity ([ADR-0085](0085-the-agent-activity.md)) runs in one
  worktree per root run and returns the agent's answer, not the files it
  changed. Nothing records what the worktree holds. ADR-0085 section 11
  requires `centurion.agent@1` to stay unchanged.

## Decision

### 1. The gate

> **Amended, if accepted:** [ADR-0094](0094-gates-answers-and-steering-in-the-store.md) (proposed) sections 3 to 5 record the gate in Centurion's store. The prompt becomes the fixed reference `centurion gate <key>`, and a reader no longer finds a gate by the `[gate <name>] ` prefix.

The library ([ADR-0088](0088-the-workflow-library.md)) gains
`wf.gate(name, summary)`. It records one engine interaction of type
`question` under the key `phase-N.gate-M`, drawn from the same counter as
agent and parallel calls, so replay makes the same call.

- `name` is 1 to 64 characters of `[a-z0-9._-]`. `summary` is a non-empty
  string. A bad one is refused with `invalid_gate`.
- The prompt is `[gate <name>] <summary>`. A reader finds a gate by the exact
  prefix `[gate <name>] ` on a `question`; nothing else marks it.
- It returns `approved, answer`, where `answer` is `{decision, reason,
  by_claimed, interaction_id}` and `decision` is `approve` or `reject`.
- The call ends the run through `workflow.fail`, like every library refusal.
  It is refused inside a `parallel` thunk with `gate_in_thunk`.
- Gates are allowed in child runs. This is how the stage workflows of piece e
  will ask for approval inside a stage, and a person finds them across the
  run tree (section 3).
- **The answer grammar fails closed.** The answer is read as:
  1. a JSON object `{decision, reason?, by?, interaction_id}` with `decision`
     `approve` or `reject`;
  2. the plain text `approve`;
  3. `reject`, or `reject: <reason>`;
  4. any other text: a reject, with the text as its reason.

  A typo can stop a run. It cannot approve one.
- **No expiry.** The library sets none, because the engine ends an expired
  interaction with a bare `interaction_expired` that carries no gate, no
  phase and no logs.

**Deadline precondition (verified).** The run deadline is absolute and is
checked when an activity is claimed (engine fact 4). A gate that stays open
past the deadline lets the run continue, and the next activity call ends it
with `run_deadline_exceeded`. A gate-bearing run therefore needs a
`run_deadline_ms` that covers the human wait. The default budget is 30
minutes. The host budget profile that piece e chooses must meet this; until
then gates suit only short waits. A test starts a run with a short deadline,
leaves the gate open past it, approves, and expects `run_deadline_exceeded`
on the next agent call, so the precondition is recorded as behaviour.

### 2. Addressing

A gate is answered by its **interaction id**. An id names one interaction, so
an answer cannot land on the next gate if the one it named was settled.

- `centurion gate approve|reject <interaction-id>` takes the id.
- `<run> [--gate NAME]` is a convenience. It resolves to an id only when
  exactly one pending gate matches across the run's tree (the root and every
  descendant), by name when `--gate` is given. Zero or several matches are a
  usage error that lists the candidates. The command prints the id it
  resolved before it answers.
- A stale id (the gate is settled, or the run has ended) is refused.

### 3. Listing across the run tree

`centurion --json gate list <run>` (the global `--json` goes before the command
words) lists the pending interactions of the run's whole tree: it lists
interactions without a run filter and keeps those whose run is the run named or
lies below it, found by walking `parent_run_id` through `run.get` (or the
in-process repository). Each row has the id, the run, the gate name and the
summary. A pending interaction that is not a gate is marked as such, not
hidden. `run watch` shows `Awaiting gate <name> (<interaction id>)`.

The summary is untrusted text: a workflow may quote agent output in it.
Every client escapes it.

### 4. Steering

> **Amended, if accepted:** [ADR-0094](0094-gates-answers-and-steering-in-the-store.md) (proposed) section 6 records the note in Centurion's store. The signal carries only `{note_id}`.

Steering is a signal named `centurion.steer` with the payload `{note, by}`.
The inbox proposed the name `steer`; the namespaced name is chosen here and is
an open point.

- `wf.steering()` returns the notes queued so far, `{{note, by_claimed},
  ...}`. It polls with `workflow.receive` and `timeout_ms = 0` under the keys
  `phase-N.steer-M`, until the inbox is empty. A note sent after a drain waits
  for the next drain.
- It is refused inside a thunk with `steering_in_thunk`, and a bad argument
  with `invalid_steering`.
- **The conductor owns the drain.** The root run receives the signal, so the
  conductor calls `wf.steering()` between stages and passes the notes to its
  children as input. A child does not drain.
- `centurion steer <run> <note>` sends the signal through `runtime::signal`,
  the way `run signal` does. The note is non-empty text, bounded by the
  engine's signal payload limit. The run must be live: an ended run is
  refused.

### 5. Who acted

> **Amended, if accepted:** [ADR-0094](0094-gates-answers-and-steering-in-the-store.md) (proposed) sections 4 and 5 record the answer, its reason and its approver, and the gate's settlement, in Centurion's store. The engine answer carries only the decision and ids.

Every mutation (`gate approve`, `gate reject`, `steer`) sends a request key,
`--key` or one the command makes, so the engine's request ledger records the
principal with the answer.

`by` in a payload or answer is filled **only from that principal**, never
from a flag: there is no `--by`. The workflow sees it as `by_claimed`. It is a
copy of what the client sent, and not an authority, until `centuriond`
stamps actors on the server side (R74, R75). A reader that treats `by_claimed`
as the actor is wrong today.

Another principal that does not own the run gets `not_found`, as the engine
does for every owner check.

**The bypass.** The engine's own `interaction answer` and `run signal`, which
Centurion also exposes, answer or steer with any text and no rule about
gates. They are an equivalent path around everything above. They stay until
the engine has an action rule (the inbox's part 3, R75): that is an engine
ADR and the owner's call. This ADR does not claim to enforce who may approve.

### 6. Transport

> **Amended, if accepted:** [ADR-0094](0094-gates-answers-and-steering-in-the-store.md) (proposed) section 0 adds the store identity check and says when a CLI writer may migrate; section 4 gives the order of a `gate approve` or `gate reject`.

A gate is listed and answered through the daemon when one serves the
database, using `engine::client`, as the colours session commands do, and
in-process otherwise. Steering is always in-process through
`runtime::signal`: the engine has no `run.signal` operation on the wire.

This falls short of R76, which wants every action through the daemon. The
next step is an engine `run.signal` operation, which needs an engine ADR and
is the owner's call. No engine change is made here, and `extern/` is
untouched.

### 7. The workspace snapshot

> **Amended, if accepted:** [ADR-0095](0095-workspace-snapshots-in-the-store.md) (proposed) records the snapshot in Centurion's store. The effect log keeps only a by-product, and the capability's input becomes `{label, key}`.

`centurion.agent@1` stays unchanged (ADR-0085 section 11). A new read-only
host capability, **`workspace.changes`**, with the contract
`centurion.workspace@1`, is registered beside `agent.run`. It reads the root
run's existing worktree; it creates none. With no worktree yet it returns
`{error: "no_worktree"}`. A workflow reaches it through the Lua activity
`centurion.workspace@1` (idempotent, requiring the `workspace.changes` grant),
whose input is `{"label": text}`: at most 128 bytes of UTF-8 without
control characters, naming the call in the effect record and never reaching git.
(ADR-0091 section 5 adds an optional `branch` to this input, which asks the
repository instead of the worktree.)
The capability defaults to `run_again`, because a read repeats safely.

**Grant.** `workspace.changes` is declared in the bundle manifest with
`{"repository": "/abs/repo"}`, validated by the same check `agent.run` makes
(absolute, normalized, equal to its realpath, a non-bare git work tree), and
the worktree's git common directory must equal the repository's, as in
ADR-0085 section 6. It has no other limit. Admission is by the same
provenance rule as `agent.run`. Ordinary-bundle admission (piece a) may need
to list the capability; it is read-only and confined to the run's worktree.

**Result.** At most 65,536 bytes of JSON:

```json
{
  "base_commit": "<sha the worktree began at>",
  "head": "<sha of HEAD in the worktree>",
  "files": [{"path": "src/a.cpp", "status": "M", "added": 12, "removed": 3}],
  "diff": "<unified diff, at most 32 KiB>",
  "truncated": false
}
```

- `files` has at most 256 entries. A path is at most 1,024 bytes; a longer
  path is cut on a UTF-8 boundary and marked with `path_truncated: true`.
  `status` is `A`, `M`, `D` or `T`, and `?` for an untracked file that is not
  ignored. The list itself takes at most 32 KiB of the result, so the diff keeps
  room. Bytes of a path or a diff that are not UTF-8 are shown as U+FFFD.
- `base_commit` is where the worktree began, the oldest entry of its HEAD
  reflog (HEAD when that is missing). A commit made in the worktree moves
  `head` and leaves the diff against `base_commit`.
- `diff` covers tracked changes against `base_commit` and untracked,
  non-ignored files. It is built through a private temporary
  `GIT_INDEX_FILE` and a private object directory, with the repository's own
  objects as an alternate, so neither the worktree's index nor the repository's
  objects are written and the index's mtime does not change. It is cut at
  32 KiB on a UTF-8 boundary, and further when its JSON escaping would take the
  whole result past 65,536 bytes.
  `truncated` is true when any cap cut the result.
- A git failure returns `{error: "git_failed"}` and never fails the activity.
  So do a worktree that is not a work tree of the granted repository, a
  cancellation and a passed deadline. A worktree path that is a link is refused
  the same way.
- The snapshot describes the whole shared worktree. Parallel children's writes
  are mixed, and a 32 KiB diff can hide most of a large change.

**Git hardening.** Git runs with `--no-optional-locks`,
`GIT_CONFIG_GLOBAL=/dev/null`, `GIT_CONFIG_NOSYSTEM=1`, hooks, fsmonitor,
external diff, textconv and attribute and ignore files off, an empty
`HOME` and an explicit environment. The
**residual risk**: repository-local git configuration, which an agent cannot
normally write, can still define filter drivers that a `.gitattributes` in the
worktree selects. A test shows a `.gitattributes` naming a filter does not run
it with global and system configuration off, but a repository whose own
`.git/config` defines the driver is not covered. Closing it fully needs
`--attr-source` or a git version floor, neither of which is decided here.

**Content.** The diff holds tracked file contents, so any secret an agent
wrote reaches the effect log, which records the output verbatim. A
`workspace.changes` call is recorded as any capability call is, and replay
returns the recorded snapshot.

**Library.** `wf.changes(label)` calls the capability under `phase-N.changes-M`
and returns the snapshot, or `nil, err`. It is sequential only. The authoring
guide tells authors to call it before each gate, so the person who answers
sees what changed.

### 8. Explorer and the write path (EX21)

> **Amended, if accepted:** [ADR-0094](0094-gates-answers-and-steering-in-the-store.md) (proposed) section 7 and [ADR-0095](0095-workspace-snapshots-in-the-store.md) (proposed) replace `run.effects` and the prompt regex: Explorer reads `centurion gate list --json` and `centurion workspace history --json`.

Explorer reads the recorded snapshot from `run.effects`, never from disk, and
shows pending gates across the run tree. Specs and the plan appear as changed
files until piece e writes them. Live browsing of a worktree waits on R77 and
the daemon.

**The write path is not built.** Explorer adds no write route; its eval launch
stays its only one. For a pending gate it shows copyable commands that carry
the interaction id and are shell-quoted:

```
centurion gate approve <interaction-id>
centurion gate reject <interaction-id> --reason '...'
centurion steer <root-run> '...'
```

Matching is only for `type = question` and the exact `[gate <name>] ` prefix.
The write path needs an engine action rule (R75) and the actor mapping before
Explorer may answer; the record of that next step is in Explorer's
`docs/spec.md`.

## Alternatives considered

- **An approval interaction plus a reason signal.** An `approval`
  interaction takes exactly `approve` or `reject` (ADR-0019), so it carries no reason. A
  reason would arrive as a second signal that the run must correlate with the
  interaction. Rejected for one atomic answer; the cost is that the engine's
  TUI and CLI show a question as "Awaiting a response" and fail-closed parsing
  turns a typo into a reject. This is an open point.
- **Fail open on unrecognised text.** A typo would approve. Rejected.
- **A gate that expires.** The engine ends an expired interaction with a bare
  `interaction_expired`, losing the gate name, phase and logs. Rejected.
- **A `--by` flag.** A caller could name anyone. Rejected: `by` comes from the
  principal.
- **Addressing by run id alone.** A run may hold several gates across its
  tree and an answer to the "current" one can land on the next. Rejected as
  the only form; kept as a convenience when exactly one matches.
- **Add a `files` or `diff` field to `centurion.agent@1`.** It couples a
  read to every launch and changes a contract ADR-0085 froze. Rejected for a
  separate read-only capability. The owner may prefer a `centurion.agent@2`
  result field; this is an open point.
- **Read the worktree from Explorer.** It would give Explorer a path to the
  run's machine and break when the client is remote. Rejected for the
  recorded effect output until R77.
- **Add `run.signal` to the engine now.** It is the right transport (R76) and
  needs an engine ADR first. Not done here.

## Consequences

- A person can list a run's gates and answer or steer one from the CLI, and
  the request ledger records the principal. The workflow sees only a claimed
  actor.
- A gate-bearing run needs a long enough `run_deadline_ms`. The default
  budget ends such a run at the next activity after a long wait. Piece e's
  host budget profile must meet it.
- Anyone who owns a run can answer any gate with any text, through
  `interaction answer` as well. Nothing here enforces who may approve.
- Steering is local to the machine that holds the database until the engine
  has `run.signal`.
- The host gains one capability and one grant. A bundle that requests it
  widens what the bundle may read. Its snapshots can put file contents,
  including secrets an agent wrote, in the effect log.
- The library and the authoring guidance change in the commits that build
  the calls: `references/lua.md`, `references/validation.md`, `SKILL.md` and
  `agents/workflow-author.md`.
- ADR-0085 is unchanged. No engine change; `extern/` is untouched.
- Explorer's pending-gate view and workspace view are read-only, and its
  commands for answering are text to copy.

## Open points

For the owner to confirm:

1. A `question` interaction with a text grammar versus an `approval`
   interaction plus a reason signal.
2. Fail-closed parsing: any unrecognised text rejects.
3. The steering signal name: `centurion.steer`, against the inbox's `steer`.
4. Local steering until the engine has `run.signal` (an engine ADR, your
   call), and the engine action rule for R75, which closes the bypass.
5. A separate `workspace.changes` capability, against a `centurion.agent@2`
   result field.
6. The 32 KiB diff cap and the 65,536-byte result cap.
7. The deadline precondition: gates suit only short waits until piece e's
   host budget profile covers the human wait.
8. Whether ordinary-bundle admission lists `workspace.changes`.
