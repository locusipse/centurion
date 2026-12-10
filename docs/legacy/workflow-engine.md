# Centurion Workflow Engine Specification

## Status and scope

**Moved to centurion-engine.** See its [architecture](https://github.com/locumipsum/centurion-engine/blob/master/docs/architecture.md) and [ADRs](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/README.md); this copy is historical and not authoritative.

This document is the source of truth for the **deterministic workflow replay
engine**: how a frozen workflow definition becomes a durable run, how that run
is evaluated, suspended, recovered, and controlled, and the contract that keeps
evaluation reproducible. It describes the *target* architecture in a timeless
voice. Whether a given piece exists today is answered only by the
[implementation status](#implementation-status) matrix below — the prose does
not hedge with "currently" qualifiers.

This engine owns:

- workflow **definitions** (immutable, versioned, frozen source) and **runs**
  (durable execution instances) and their state machine;
- the **evaluator** contract and its per-engine-version Lua host surface;
- the **command-history replay** protocol and nondeterminism detection;
- the **worker** (claims a runnable run, owns its evaluator coroutine) and the
  **supervisor** (continuous bounded admission);
- **recovery / auto-resume** after an interrupted evaluation;
- **run control** — pause, cancel, and safe quiescence.

It explicitly does **not** own, and only references at the seam:

- **activity execution** — leases, heartbeats, effect-class reconciliation, and
  the activity worker/supervisor. See [tech-spec.md](tech-spec.md) §Activity
  scheduler; the engine only *emits* activity commands and *reads* their frozen
  results.
- the **agent runtime, model router, tool gateway** — reached only *through* an
  activity (`agent.run`, `tool.call`), never directly.
- the **console / service layer** — how a run is started and followed. See
  [tech-spec.md](tech-spec.md) §Engine facade.

Related sources of truth: SQLite entities in
[data-model.md](data-model.md); decisions in [adr/](https://github.com/locusipse/products/tree/main/centurion/adrs) (notably
[ADR-0018](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0018-durable-run-control-and-safe-quiescence.md),
[ADR-0019](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0019-durable-workflow-interactions.md),
[ADR-0022](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0022-versioned-builtin-workflow-evolution.md)); delivery
sequence in [roadmap.md](roadmap.md); the accepted gap worklist in
[gap-analysis.md](gap-analysis.md).

## Implementation status

Timeless prose above; ground truth here. `Built` = implemented and exercised;
`Partial` = a narrow slice exists, delta noted in the referenced source;
`Planned` = specified, not yet bound.

| Capability                                             | Status  | Reference |
|--------------------------------------------------------|---------|-----------|
| Immutable versioned definitions (frozen source + hash) | Built   | `store.cppm` `workflow_definition` |
| Run state machine (12 states)                          | Built   | `store.cppm` `run_status` |
| Evaluator registry, per-engine-version dispatch        | Built   | `workflow.cppm` `evaluator_registry` |
| `fake-1` fixture evaluator                             | Built   | `engine.cpp` `fake_workflow` |
| Lua evaluators `completion_v0` / `durable_v1` / `durable_v2` | Built | `lua.cpp` |
| Command-history replay + nondeterminism detection      | Built   | `workflow.cpp`, `lua.cpp` |
| Activity command seam (`schedule_activity`)            | Built   | `workflow.cppm` `activity_command` |
| Interaction command seam (`request`/`waiting_interaction`) | Built | ADR-0019, `lua.cpp` |
| Worker claim / `admit_pending` / `dispatch_one`        | Built   | `workflow.cpp` `workflow_worker` |
| Continuous supervisor (poll + notifier wake + bound)   | Built   | `workflow_supervisor::run` |
| Startup recovery & auto-resume                         | Built   | `engine-supervision.cppm` `recover_workflows` |
| Run control: pause / cancel / quiesce reconcile        | Built   | ADR-0018, `reconcile_run_controls` |
| Lua sandbox (no stdlib, memory/instruction caps)       | Built   | `lua.cpp` |
| Non-`pure` effect classes callable from Lua            | Partial | `lua.cpp` `run_activity` — effect hardcoded to `pure` |
| Run-level budget enforcement from Lua                  | Partial | policy frozen in definition; not enforced in host surface |
| Typed helpers: `gate.run`, `child`, `parallel_children`, `timer.sleep`, `context.*`, `artifact.reference` | Planned | tech-spec.md §Lua host surface |
| Child workflows + parent/child cancellation propagation | Planned | `root_run_id_` lineage exists; no Lua binding |
| `continue_as_new` / history-size rollover              | Planned | tech-spec.md §Workflow versioning |
| Traced graph preview                                   | Planned | tech-spec.md §Workflow semantics |

## Architectural principle

> Lua controls the workflow. C++ enforces durability, state transitions,
> permissions, budgets, isolation, recovery, and effect execution.

The SQLite database is the authoritative state. A Lua VM, an evaluator
coroutine, or an in-memory worker object may be destroyed and recreated without
losing committed progress. **Coroutine frames are never written to SQLite.**
Recovery reconstructs intent from durable rows and events and launches fresh
coroutines to continue it — deterministic replay, not suspended stacks, is the
recovery model.

## Core model

### Definition

A workflow definition is an immutable, versioned record. Updating a file
produces a *new* version; a running workflow never mutates its own source. Each
definition freezes:

| Field                    | Meaning |
|--------------------------|---------|
| `name_` + `version_`     | Monotonic version within a name. |
| `source_` + `source_sha256_` | Exact frozen Lua source and its digest — the compatibility artifact. |
| `lua_version_`           | Language line (e.g. `5.5`). |
| `engine_version_`        | Evaluator/host-API contract key (e.g. `lua-5.5-v1`). |
| `capabilities_json_`     | Declared host capabilities, audited at startup. |
| `default_policy_json_`   | Budgets, resume policy, model profile, tool capabilities. |
| `origin_`                | `builtin` / `file` / `generated` / `imported`. |

Source is the compatibility artifact, **not** bytecode. A frozen run always
replays against the exact bytes recorded with it.

### Run

A run is one durable execution of a definition. Beyond its definition
reference and status it carries the lineage and replay counters that make
recovery safe:

- `root_run_id_` — the root of this execution tree (child-workflow lineage).
- `auto_resume_` — whether startup recovery may resume it.
- `control_intent_` — the current durable operator intent (`pause` / `cancel`),
  or none.
- `replay_count_` — completed deterministic evaluations (each committed command
  or terminal decision increments it).
- `resume_count_` — completed interruption recoveries.
- `last_event_sequence_` — the latest committed history sequence; every
  transition is optimistically fenced on it.

### Run state machine

```mermaid
stateDiagram-v2
    [*] --> pending
    pending --> runnable: admitted
    runnable --> running: worker claims
    running --> waiting_activity: schedule_activity
    running --> waiting_user: request_interaction
    running --> completed: workflow.complete
    running --> failed: workflow.fail / evaluator error
    running --> nondeterministic: history mismatch
    running --> suspended: evaluation interrupted (crash)
    waiting_activity --> runnable: activity result committed
    waiting_user --> runnable: interaction answered / expired
    waiting_retry --> runnable: durable retry timer fires
    suspended --> runnable: auto_resume
    runnable --> paused: operator pause converges
    paused --> runnable: operator resume
    running --> cancelled: cancellation fences the tree
    completed --> [*]
    failed --> [*]
    cancelled --> [*]
    nondeterministic --> [*]
```

Terminal states: `completed`, `failed`, `cancelled`, `nondeterministic`.
Ownership of each transition is strict — for example, only startup recovery
promotes `suspended → runnable`, and only activity completion, timers, or
operator action move a run out of a `waiting_*` state. Startup recovery never
promotes `waiting_activity`, `waiting_retry`, `waiting_user`, `paused`, or
`pending` (see [Recovery](#recovery-and-auto-resume)).

## Deterministic replay contract

This is the heart of the engine. An evaluation is a **fresh Lua state** that
loads the frozen source, replays committed history, and stops at the first of:
complete, fail, wait, or one new durable command. The evaluator coroutine never
spans a durable wait.

### Command history

Every effectful host call emits a **command** with a stable `command_key_`.
During evaluation, for each command the workflow reaches:

1. **Recorded, matching** — the next command in history has the same key, type,
   and canonical input → return its recorded result (or reproduce its waiting
   state) and keep replaying.
2. **New** — no recorded command at this position → atomically append the event,
   insert the command row, move the run to its `waiting_*` state, and **stop**.
3. **Mismatch** — recorded history disagrees with the emitted command → mark the
   run `nondeterministic` and perform no new effect.

```mermaid
sequenceDiagram
    participant L as Lua evaluation (fresh state)
    participant W as workflow_worker / supervisor
    participant D as SQLite
    participant A as activity worker

    L->>W: workflow.activity(key, type, input)
    W->>D: read command at this position
    alt recorded completion exists
        D-->>W: recorded result
        W-->>L: return result, continue replay
    else first new command
        W->>D: ONE txn: event + activity row + waiting_activity
        Note over L,W: evaluation ends here
        A-->>W: activity result (separate supervisor)
        W->>D: ONE txn: completion + runnable
        W->>L: re-evaluate from frozen source
    else history mismatch
        W->>D: mark run nondeterministic
    end
```

### Nondeterminism detection

Determinism is verified *twice*, on both sides of the boundary:

- **In-evaluation (Lua):** `run_activity` in `lua.cpp` compares each replayed
  command's position and key against recorded history, and fails the evaluation
  on a resume-before-terminal or a failed/cancelled/abandoned dependency.
- **At the worker:** every `evaluation_result` carries `replayed_commands_` and
  a unified `command_order_` (activities and interactions in source order). The
  worker compares this trace against every recorded `activity.scheduled` /
  `interaction.requested` event and its immutable row — key, type, effect class,
  idempotency key, canonical input + hash, and frozen policies — before
  accepting a new command or terminal decision. A missing, extra, reordered, or
  changed command transitions the run to `nondeterministic` and schedules
  nothing.

### Command identity

Effectful commands require explicit stable IDs. Array position alone is
insufficient for dynamic fan-out where order may change; a child or fan-out key
must be stable across replays. Canonical command inputs are normalized JSON with
deterministic object-key ordering; inputs containing unavailable runtime values
are rejected before history comparison.

### Sandbox

Workflow Lua must not directly observe nondeterministic state. The evaluator
opens **no** standard libraries; `os`, `io`, `package`, `require`, `dofile`,
`loadfile`, `debug`, wall-clock/CPU time, randomness, environment, and raw
filesystem/network access are all absent. A counting allocator caps Lua-owned
memory (default 4 MiB) and an instruction hook caps execution (~1M VM
instructions). Chunks load in text-only mode. Time, randomness, filesystem
reads, Git state, external commands, and model calls are **only** reachable as
typed activities whose results enter history.

## Evaluators and the host surface

An **evaluator** is a coroutine `evaluator_context -> task<evaluation_result>`
registered under an exact `engine_version_` key in the `evaluator_registry`. A
run resolves its evaluator by the definition's frozen engine version; an
unsupported version leaves the run `runnable` without accumulating retries
(forward/backward compatibility is explicit, never silent).

Registered engine versions:

| Engine version   | Host surface |
|------------------|--------------|
| `fake-1`         | Non-Lua fixture: completes with input, or emits one pure `fake.echo` command. Proves ownership/history/idempotency/restart. |
| `lua-5.5`        | `completion_v0`: `workflow.complete(result_json)` only. |
| `lua-5.5-v1`     | `durable_v1`: adds `workflow.input()` and `workflow.activity(key, type, input_json)`. |
| `lua-5.5-v2`     | `durable_v2`: adds `workflow.interact(key, interaction_json)`. |
| `lua-5.5-v3`     | `durable_v3`: resolves a scheduled activity's effect class and pinned contract row from the host's registered, authorized extensions instead of accepting a caller-controlled assertion. Registered only when a composition root supplies an `extension::registry` (ADR-0052). |
| `lua-5.5-v4`     | `durable_v4`: adds `workflow.hold(label)` and `workflow.release(label)`, the journaled liveness-hold pair (ADR-0054). Gated with `lua-5.5-v3`, which it otherwise matches exactly. |

The registered host-function set is frozen by a test; any expansion is a
security and compatibility decision, gated by an ADR. A new capability lands on a
**new** engine version rather than widening an existing one: the surface a
definition was admitted with is part of what its committed history means, so a run
committed against `lua-5.5-v3` keeps finding `workflow.hold` absent and calling it
an error.

### `workflow.activity(command_key, activity_type, input_json)`

Emits an activity command. `activity_type` is a lookup key into the C++
activity registry — Lua names *which* effect to run and its input; it does not
and cannot provide the effect implementation. In the current `durable_v1`
binding the effect class is fixed to `pure`, with no idempotency key or timeout,
empty reconciliation/late-result policies, and `{"max_attempts":1}` — see the
`Partial` row above for the widening path.

### `workflow.interact(command_key, interaction_json)`

Emits a normalized interaction (question / approval / choice) with a prompt,
optional choices, and optional absolute expiry. First encounter inserts one
interaction row, appends `interaction.requested`, and moves the run to
`waiting_user`; no Lua stack spans the wait. On replay, pending reproduces the
wait, answered returns the exact frozen answer bytes, and terminal states
produce stable results. See ADR-0019.

### `workflow.hold(label)` / `workflow.release(label)` — `lua-5.5-v4`

Declares that this run must keep the host alive, and withdraws the declaration.
Neither call touches a live registry, and that is the design rather than an
omission: the evaluator destroys its `lua_State` at every suspension and
re-executes the whole script on each evaluation, while `host::liveness_registry`
*counts* rather than deduplicates, so a host function that acquired directly would
take a fresh hold on every replay and the host would never retire.

Instead each call records a **decision** at its ordinal. The first evaluation to
reach an ordinal emits it as new and the worker commits it to durable history as a
`liveness.decided` event; every later evaluation finds it in the journal and
reconstructs it, consulting nothing live. A decision that diverges from what
history committed fails the run as `nondeterministic`, exactly as a diverging
command history does.

The script supplies the label only — the run id half of the registry key comes
from the run, so a script cannot attribute its hold to another run. The label is
bounded at 64 bytes and restricted to `A-Z a-z 0-9 . : _ -`, refused at
acquisition with a diagnostic naming the offending offset and the byte in hex.

A host derives its live holds by folding each non-terminal run's journal
immediately before every retirement decision, so **release at run termination
happens by the run leaving the non-terminal set** — completion, failure,
cancellation, nondeterminism and a crashed process alike, with no release
statement required. Recovery is the same fold, run before admission opens. A
derived hold defers *idle* retirement only and is never a required hold, so one
unreadable journal row defers retirement rather than wedging admission. See
ADR-0054.

### Target host surface `[Planned]`

The intended surface adds typed orchestration verbs that compile to the same
durable commands: `gate.run`, `workflow.child` / `workflow.parallel_children`,
`timer.sleep`, `context.get` / `context.write`, `artifact.reference`, and
`workflow.check_budget`. Named child workflows with JSON inputs are preferred
over arbitrary Lua closures so command identity stays serializable.

## Worker

`workflow_worker` claims runnable projections and owns their evaluator
coroutines. It never spans a durable wait — it drives one evaluation to its
terminal disposition and commits the result.

- **`admit_pending()` / `admit_one(snapshot)`** — optimistically transition
  `pending → runnable`, fenced on the observed sequence. Conflicts (a racing
  admitter) are skipped so exactly one admitter commits.
- **`dispatch_one(scope)`** — claim at most one compatible runnable run
  (`runnable → running` + `workflow.running`), resolve its evaluator, supply the
  frozen definition and pre-claim history, and spawn the evaluator into the
  caller-owned `scope`. Returns `true` when a run was claimed, `false` when idle.
- **`request_stop(run_id)`** — cooperatively stop one live evaluator (used by
  pause/cancel reconciliation).
- **`evaluator_drained(run_id)`** — positively observe that no evaluator
  coroutine is live for a run (a precondition for safe quiescence).
- **`active()`** — current logical workflow concurrency.

On the evaluator's terminal `evaluation_result`, the worker performs the
determinism check, then commits exactly one of: completion, failure,
`waiting_activity` + scheduled activity, or `waiting_user` + requested
interaction. Each commit increments `replay_count_`.

## Supervisor

`workflow_supervisor::run()` is the continuous bounded
dispatcher — one coroutine on the daemon's serialized executor. Each iteration:

1. **Fail fast** on any observed evaluator-child exception (drain, return error).
2. **Subscribe to the notifier before the store scan**, so a commit that races
   the scan still wakes the sleep and no hint is lost between scan and sleep.
3. **`control_reconcile_()`** — the daemon-supplied hook that reconciles
   run-control intent and expires due interactions (see
   [Run control](#run-control)).
4. **`admit_pending()`** — promote pending runs.
5. **Dispatch** — `dispatch_one()` in a loop while `active() < max_concurrency_`.
6. **`sleep_for(poll_interval_, wake_source)`** — sleep until the interval
   elapses or the notifier / cancellation fires an early wake.

It is therefore an **event-driven poll loop**: nominally every `poll_interval_`
(250 ms default), woken early by any committed event. Cancellation drains the
private work scope before returning; a shutdown mid-evaluation leaves a `running`
projection for the recovery path rather than inventing a terminal result.

Only one supervisor owns a run at a time. The first implementation uses one
daemon process and an in-process ownership map; durable leases preserve the
option of multiple workers later without claiming distributed scheduling.

## Activity and interaction seam

The engine causes effects *only* by emitting a command that a **different**
subsystem executes. This is the load-bearing decoupling:

```
workflow evaluation ──emits──▶ activity/interaction command  (durable)
        │                               │
        │ (evaluation ends)             ▼
        │                        activity worker / operator
        │                               │ commits result
        ▼                               ▼
   re-evaluated from frozen source ◀── run returns to runnable
```

No coroutine — Lua or C++ — stays alive across the wait. The durable SQLite
state is the entire continuation. This is exactly what makes a daemon restart
mid-activity recoverable, and it is why the workflow engine and the activity
scheduler are separate supervisors driving separate tables.

## Recovery and auto-resume

`recover_workflows` (`engine-supervision.cppm`) runs at startup, before worker
admission, over every non-terminal run:

- A run bearing `control_intent_` is **deferred** — control reconciliation owns
  it, not recovery.
- `running` is treated as an interrupted evaluation: transition to `suspended`
  with a `workflow.suspended` event.
- `suspended` **and** `auto_resume_`: transition to `runnable`, append
  `workflow.resumed`, increment `resume_count_`. The suspend and resume are two
  separate transactions so a crash between them is safe to retry.
- `pending`: admit to `runnable`.
- `waiting_activity` / `waiting_retry` / `waiting_user` / `paused`: **not**
  promoted — their transitions are owned by activity completion, timers, or
  operator action.

Auto-resume policy is snapshotted per run (daemon-restart and worker-lost
automatic; waiting-user, policy-violation, nondeterminism, and iteration-cap
manual). Recovery decisions and outcomes are appended to history.

## Run control

Pause and cancel are durable intents, not in-memory flags. Post-commit
notifier wakes are hints; the authoritative control state is always
reconstructed from SQLite. See [ADR-0018](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0018-durable-run-control-and-safe-quiescence.md).

- **Pause** first commits durable intent and stops new evaluator, activity,
  timer, interaction, and child admission. `paused` is written only after the
  owned tree has no live evaluator, no claimable/running activity, and no
  unresolved reconciliation. Pre-pause effects may settle under their frozen
  policy but cannot make an intent-bearing run runnable.
- **Resume** releases only the matching propagated pause lineage.
- **Cancel** atomically covers every owned non-terminal descendant and work
  item, advances a run cancellation generation, and fences worker completions
  whose lease or cancellation generation is stale.

`reconcile_run_controls` (`engine-supervision.cppm`) is the reconciler invoked
each supervisor poll: it requests evaluator stop for every controlled run,
routes `cancel` intents to the activity worker's run-stop, groups `pause`
lineage by control origin, and — once evaluators are positively drained —
presents drained run IDs to the store's `quiesce` safe-point transaction.
Evaluator drain is a positive in-memory observation (`evaluator_drained`), so a
restarted worker with an empty live registry converges without needing to
persist an in-memory acknowledgement.

## Versioning and compatibility

Each run stores an immutable definition reference, exact source, SHA-256, Lua
version, engine compatibility version, declared capabilities, and policy
snapshot. Compatibility versions cover the Lua host API, workflow source,
command input/result schemas, event payloads, activity implementations, and
prompt adapters. A new upstream Lua line becomes the active adapter under a new
engine-version key; already-frozen definitions retain their original key, so
their replay contract stays explicit and a frozen run never silently adopts
changed semantics.

Dynamic evolution creates and validates a child workflow or a new version at an
explicit adoption point, with an event recording the source hash and approval
decision. Long histories roll over via `continue_as_new` at a safe command
boundary `[Planned]`; replay-count, command-count, and history-size ceilings
force a deterministic rollover before a run becomes unbounded.

## Invariants

The rules that must hold for the engine to be correct:

1. **Fresh state per evaluation.** No live Lua stack is ever serialized or
   resumed; every evaluation replays from frozen source.
2. **No coroutine spans a durable wait.** The evaluator stops at the first new
   command; the continuation is durable state, not a suspended frame.
3. **No transaction spans a `co_await`.** A command is committed before its
   effect is awaited; a result is committed before a dependent evaluation wakes.
4. **One new durable command per evaluation**, then stop.
5. **Determinism is verified before any new effect** — mismatches fail closed to
   `nondeterministic`.
6. **Every transition is optimistically fenced** on `last_event_sequence_`.
7. **Effects cross out only as typed activity/interaction commands** — Lua never
   touches the clock, network, filesystem, or randomness.
8. **Transition ownership is strict** — recovery, activity completion, timers,
   and operator action each own a specific set of transitions and no others.

## Cross-references

- [tech-spec.md](tech-spec.md) — runtime topology, activity scheduler, agent
  runtime, model router, console/service layer.
- [data-model.md](data-model.md) — the `workflow_definition`, `workflow_run`,
  `workflow_event`, `activity`, and `interaction` tables and their transitions.
- [adr/0018](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0018-durable-run-control-and-safe-quiescence.md) — run control
  and safe quiescence.
- [adr/0019](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0019-durable-workflow-interactions.md) — durable interactions
  (`lua-5.5-v2`).
- [adr/0054](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0054-journaled-lua-liveness-holds.md) — journaled liveness holds
  (`lua-5.5-v4`).
- [adr/0022](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0022-versioned-builtin-workflow-evolution.md) — versioned
  builtin workflow evolution.
- [roadmap.md](roadmap.md) — delivery sequence and milestone status.
- [gap-analysis.md](gap-analysis.md) — accepted gap worklist.
