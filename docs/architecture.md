# Centurion architecture

How Centurion is built. What it does is in [spec.md](spec.md); why each choice
was made is in [the ADR index](adr/README.md). The pieces still to build, and
what each depends on, are in the [construction plan](substrate-roadmap.md).

## Boundary with the engine

Centurion is a consumer of
[centurion-engine](https://github.com/locusipse/centurion-engine), the pure
durable workflow engine
([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)).

**The engine-boundary test.** If an application with no AI in it (media-vault
is the standing example) cannot use a feature, the feature belongs in
Centurion, not the engine. The engine never learns the words model, prompt,
token or tool, nor plan, spec, comment or annotation: Centurion's application
data lives in [Centurion's own store](#centurions-store), and the engine carries
ids and opaque payloads only ([ADR-0084](adr/0084-centurion-keeps-its-own-store.md),
[ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md)). A feature Centurion
needs from the engine lands there first, with an engine ADR where the engine's
guide requires one.

The separation is checked by `scripts/check-boundary.py`, run by `make test` as
`centurion.docs.boundary` with a self-test that plants each violation. It fails
when `src/store` or `migrations/` name `ATTACH`, the engine's migrator or an
engine table; when a registration the engine sees (the activities, capabilities,
signal and interaction prompt registered in `src/host` and `lua/workflow.lua`, and
the activity-key templates such as `phase-N.document-M` in `lua/*.lua`) or a key or
child group name in the delivery bundles (`plugins/centurion/delivery`,
`lua/delivery.lua`) contains one of those words; and when `src/cmds` parses the old `[gate ` prompt
marker or reads a signal payload. What an activity result, a signal or a prompt
carries into the engine's history is a by-product: the store is the record. A
workflow never copies application text into what the engine stores in its failure
and completion record: a rejected gate ends the run with its code and the gate's
key, and the reason is read with `centurion gate list`.

| The engine ships | Centurion implements |
|---|---|
| Workflow execution, replay, scheduling, runs and their state | Every capability it uses ([ADR-0063](adr/0063-effects-reach-the-world-through-granted-capabilities.md)) |
| The capability interface and example capabilities, none of its own (engine ADR-0030) | The Lua library of activities: model calls, tools |
| Lua activities over capabilities (engine ADR-0031) | The Lua loop framework and the loops |
| The effect log (engine ADR-0032) | The content-block format and provider adapters ([ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md), proposed) |
| Child runs (engine ADR-0015), interactions, signals and timers | The eval runner ([ADR-0061](adr/0061-lua-evals-beside-the-code.md), proposed) |
| The socket protocol and daemon (engine ADR-0014), the command families (engine ADR-0025) | The loop authoring skills, as a plugin folder |

Promoting a capability later to a third repository or into the engine is not
decided.

## Parts

```mermaid
flowchart TD
    cli["centurion CLI<br/>src/cmds/centurion"]
    daemon["centuriond (planned)"]
    host["centurion.host<br/>src/host: registry and runtime options"]
    runtime["engine runtime<br/>workflows, replay, runs"]
    registry["extension registry"]
    activities["activities<br/>native, and Lua from the library folder"]
    caps["capabilities<br/>process.exec, clock, HTTP, file read,<br/>session (planned)"]
    impulsor["impulsor library (planned)<br/>virtual terminal, supervision,<br/>recording, events"]
    world(["the world:<br/>processes, network, files, time"])
    history[("workflow history")]
    effects[("effect log")]

    cli --> host
    daemon --> host
    host --> runtime
    host --> registry
    runtime --> registry
    registry --> activities
    activities -->|"only through the run's grants"| caps
    caps --> world
    caps -.->|"session capability links"| impulsor
    impulsor -.-> world
    runtime --> history
    caps --> effects
```

- **`centurion.host`** (`src/host/`) is Centurion's composition of the
  engine: the registry of its activities and the runtime options a Centurion
  process opens the engine with. A registry is always passed to the runtime,
  even an empty one, because a registry turns on the engine's
  contract-resolving host surfaces.
  - `centurion.host.agent_contract` (`src/host/agent_contract.cppm`) is the
    pure contract of the agent activity
    ([ADR-0085](adr/0085-the-agent-activity.md), accepted): the canonical
    input, result and grant-limits schemas and their digests, the validation
    of limits and of each call against its grant, the exact `claude -p` argv,
    and the parse of Claude Code's JSON stdout into a bounded outcome and
    answer. It runs no process and builds with or without the Impulsor
    session library.
  - `centurion.host.agent_run` (`src/host/agent_run.cppm`) is the runner of
    one call. It takes an explicit scope (root run id, run and activity ids,
    origin, deadline, cancellation) instead of the engine's capability
    context, so it needs nothing the engine pin does not have. `run` admits
    only origin `file` (a refusal otherwise, before any effect); resolves
    `claude` (host option, then `CENTURION_CLAUDE`, then `PATH`, always
    absolute) and requires version 2.1.337 or later; takes an exclusive lock
    beside the worktree and creates or verifies `<worktrees root>/<root run
    id>`; then runs one `claude -p` through `session_process::run` with an
    explicit environment, a 1 MiB stdout bound, a 32 KiB cast and the smaller
    of the call's and the attempt's deadline, and parses the stdout with
    `agent_contract`. It blocks until the call ends, so its caller runs it on
    a thread of the capability's own pool.
    - The worktree root is `CENTURION_WORKTREES`, else
      `$HOME/.local/state/centurion/worktrees`. The first call of a run tree
      runs `git worktree add --detach <path> HEAD` with
      `core.hooksPath=/dev/null` and `core.fsmonitor=false` and an explicit
      environment, so no repository hook runs; tracked symlinks check out as
      symlinks, as the repository's own `core.symlinks` says, which every later
      git call in the worktree reads too. Later calls, child
      runs included, reuse the directory only if it is a work tree of the same
      repository (equal real git common directory). A directory of another
      repository is `worktree_mismatch`, one that is not a work tree
      `worktree_failed`. Nothing removes a worktree.
    - The evidence directory is `evidence` beside the worktrees root
      (`$HOME/.local/state/centurion/evidence`): one cast per call at
      `<run id>/<activity id>.cast`, with the cast's digest in the result.
    - Calls to `session_process::run` set its `stdout_sink_` seam to receive
      the captured stdout bytes and skip its own classification. The Colours
      path leaves the seam empty and its receipts carry no output.
    - Without `CENTURION_IMPULSOR_SESSION` the module is a stub: after
      admission it reports `launch_failure` with reason `profile_unavailable`.
    - Tests run it against `src/host/testdata/fake-claude`, a POSIX shell
      stand-in whose prompt marker selects the stdout shape.
  - `centurion.host.agent_capability` (`src/host/agent_capability.cppm`) is the
    `agent.run` v1 capability, with default `once`. It admits a call only when
    `caller_.origin_` and `granted_by_.origin_` are both `file`
    (`agent_admission_refused` otherwise), validates the grant limits and the
    call (`agent_input_refused`), adapts the engine's `capability_context`
    (`root_run_id_`, run and activity ids, deadline, cancellation) to the
    runner's scope, runs it on a small pool of its own threads so the Lua
    executor is never blocked, and returns the encoded result as both the value
    and the recorded form.
  - `centurion.host.workspace_changes` (`src/host/workspace_changes.cppm`) is the
    contract and the reader of the workspace snapshot
    ([ADR-0089](adr/0089-gates-steering-and-the-workspace-snapshot.md) section 7):
    the schemas and their digests, the validation of its `{repository}` limits
    (through `agent_contract::repository_path`) and of the `{label, key}` or
    `{label, branch}` input, the
    caps (`encode`) and `snapshot`, which runs git with an explicit environment
    in a private index and object directory. It builds with or without the
    Impulsor session library. `centurion.host.workspace_capability` is the
    `workspace.changes` v1 capability over it, with default `run_again` (a read
    repeats safely): it admits by the same provenance rule as `agent.run`, finds
    the root run's worktree with `agent_run::worktree_path` (the same directory the
    agent runner makes, and never creates it) and reads on a two-thread pool of its
    own. It takes the store's options as `store_capability` does
    ([ADR-0095](adr/0095-workspace-snapshots-in-the-store.md)): it looks
    for a snapshot under the call's key (a store reader, which never creates or
    migrates), reads git only when there is none, and writes a successful
    snapshot through `centurion.store` (first write wins), returning the
    snapshot as the value and `{record, key, sha256}` as the recorded form. It
    is the only writer of the kind. `centurion workspace history`
    (`src/cmds/centurion/workspace.cpp`) reads the rows and asks the engine only
    who owns the run.
  - `centurion.host.store_capability` (`src/host/store_capability.cppm`) is the
    `store.put` v1 capability ([ADR-0093](adr/0093-centurions-store-and-the-plan-table.md)
    section 5): the schemas and their digests, the closed `{records}` limits,
    and the call `{record, key, value}`. It admits by the same provenance rule
    as `agent.run`, takes the run id from `root_run_id_` and the writer from
    `run_id_`, validates the value in C++, and writes through `centurion.store`
    on a connection of its own, in one transaction that commits before the call
    returns, on a two-thread pool made on the first call. It defaults to
    `run_again`, because the same record again is a no-op. Its engine-visible
    names say only store, put and record. A probe (a write counter and a failure
    after the commit) is the seam for the retry, replay and resume tests.
  - `host.cpp` registers `centurion.agent@1` with `add_agent_activity`: a Lua
    activity (`return capability.call("agent.run", input, { unclear = "fail" })`),
    idempotent, requiring the `agent.run` grant, with the schema digests of
    `agent_contract`. `make_extensions` still returns an empty registry, so
    `session_run`'s private runtime, which builds its own, never serves it;
    only `main.cpp` adds the activity. `runtime_options` adds the capability
    and a grant policy that checks `agent.run`'s limits against their closed
    schema, checks on disk that the granted repository is its own real path
    and a non-bare work tree, and still refuses `session.run`.
    `add_workspace_activity` registers `centurion.workspace@1`
    (`return capability.call("workspace.changes", input)`), idempotent, requiring
    the `workspace.changes` grant, which `runtime_options` serves and whose
    `{repository}` limits its grant policy checks the same way. `main.cpp` adds the
    agent, workspace and store activities. `add_store_activity` registers `centurion.store@1`
    (`return capability.call("store.put", input)`), idempotent, requiring the
    `store.put` grant, whose limits the grant policy checks. `runtime_options`
    takes the store's file from `store::environment_location(database)` unless
    a file is given, so a test fixture that passes `<root>/centurion.db` gets
    `<root>/centurion-store.db`; `main.cpp` resolves `--database` (argv, then
    `CENTURION_DATABASE`, then `centurion.db`) before the command line is
    parsed and passes it, and a test runs a bound handler to check that the
    resolver and the engine agree.
- **The `centurion` binary** (`src/cmds/centurion/`) adds the engine's command
  families over those runtime options, plus `version`
  ([spec](spec.md#the-centurion-command)).
- **Capabilities** are C++ in `src/`, against the engine's interface.
  `agent.run` is in `src/host/`
  ([ADR-0085](adr/0085-the-agent-activity.md)); `process.exec` and `clock`
  exist in `src/process/`
  ([ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md),
  accepted; [ADR-0087](adr/0087-check-activity-and-process-exec-contract.md)).
  They enforce the grant on every call and run the supervisor off the Lua
  home thread. `centurion.process.install` registers them, with the Lua
  activities `centurion.check@1` and `centurion.commit@1` over `process.exec`, on the options of the
  general `centurion` binary: one call in its `main.cpp`, beside the host's
  composition, which it leaves as it is. The grants are checked again when a
  root run starts, by a policy wrapped around the host's.
- **The impulsor library** is a planned dependency. The session capability,
  which runs agent command-line calls in a virtual terminal, is implemented
  here and links impulsor for the terminal machinery: the virtual terminal,
  supervision, recording and events
  ([ADR-0071](adr/0071-the-session-capability-links-the-impulsor-library.md)).
  centurion then consumes two repositories, the engine and impulsor.
  How centurion pins impulsor is not decided; until it is, the one dependency
  set is the engine's ([engine.md](engine.md)).

## Code layout

- `src/libs/supervisor/`: `centurion.supervisor`, a library that runs one
  command in its own process group under a deadline and returns bounded,
  scrubbed, UTF-8 encoded output
  ([ADR-0087](adr/0087-check-activity-and-process-exec-contract.md) section 5).
  It blocks the calling thread, uses `poll()`, and has no policy, daemon or
  libuv. Its tests run `src/libs/supervisor/fixture`, a scriptable tool.
- `src/process/`: the `process` domain, with `centurion.process.grants` (the
  grant limits and their checks), `centurion.process.exec` (the `process.exec`
  capability) and `centurion.process.clock` (the `clock` capability). It
  runs the supervisor for each call on a thread executor of its own.
  `centurion.process.install` adds the capabilities, the check of their
  grants, `centurion.check@1` and `centurion.commit@1` to a runtime's options.
- `lua/`: the flat Lua library folder of
  [ADR-0066](adr/0066-where-lua-files-and-the-authoring-skills-live.md).
  `check.lua` is `centurion.check@1` and `commit.lua` is `centurion.commit@1`
  ([ADR-0091](adr/0091-the-delivery-chain.md)); CMake embeds both in the `process`
  library, so the binary carries them. `workflow.lua` is the workflow library
  ([ADR-0088](adr/0088-the-workflow-library.md)); the `host` library embeds it
  and registers it as the `centurion.workflow` module. `delivery.lua` is the
  delivery chain's module ([ADR-0091](adr/0091-the-delivery-chain.md) section 4),
  embedded and registered the same way as `centurion.delivery`.
- `plugins/centurion/delivery/`: the conductor and the six stage bundles of the
  delivery chain (spec, plan, build, review, decide, revise), with placeholders for the repository and
  program paths. They are installed bundles, not embedded code; the host
  provides the module they read.
- `src/store/` and `migrations/`: `centurion.store`, Centurion's own SQLite
  store ([Centurion's store](#centurions-store)).
- `src/host/`: `centurion.host`.
- `src/cmds/centurion/`: the `centurion` binary.
- `cmake/`: target helpers, the architecture check, the LLVM toolchain and
  lint, as in impulsor.
- `extern/centurion-engine/`: the engine, a submodule.

Named modules are `centurion.<name>`, namespaces `centurion::<name>`. Targets
are created only through `centurion_add_module()` and
`centurion_add_executable()` ([cmake/targets.cmake](../cmake/targets.cmake)).
Tests live next to the code as `*.t.cpp` (Catch2). The engine pin, how the
engine builds as a subproject and the one dependency set are in
[engine.md](engine.md).

## Centurion's store

[ADR-0084](adr/0084-centurion-keeps-its-own-store.md) and
[ADR-0093](adr/0093-centurions-store-and-the-plan-table.md) (proposed). The
engine and Centurion, the application layer, are separate: Centurion's
application data is recorded in a SQLite file of Centurion's own, and the
engine's history carries identifiers and opaque payloads only. `centurion.store`
(`src/store/`) is that file's module. It depends on the engine's SQLite layer
(`centurion_engine::store_sqlite`) and its JSON library, and on nothing of the
runtime. It never names an engine table, never attaches the engine's file and
never calls the engine's migrator.

- **Location.** `store::location(engine_database, CENTURION_STORE)`: the
  variable when it is set and not empty, otherwise `<stem>-store.db` in the
  directory of the engine's database. An engine database of `:memory:` with no
  variable has no store.
- **Migrations.** The top-level `migrations/` folder holds paired
  `NNNN_name.up.sql` and `.down.sql` scripts. CMake embeds them in a generated
  source (`file(GLOB ... CONFIGURE_DEPENDS)` and `file(WRITE)`), so an added or
  removed script rebuilds the library and an installed binary migrates a store
  outside the checkout. The engine's migrator applies them under their own
  version table, `_centurion_migrations`. SQLFluff
  lints them (`make sql-lint`).
- **Opening** ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md)
  section 0, proposed). Every open goes through the engine's connection layer
  (WAL, a busy timeout of 5000 ms, foreign keys). A writer pre-creates an absent
  file at mode 0600, so the `-wal` and `-shm` files inherit it. A writer opens in
  one of two modes: `apply` migrates the store and `require` never does (the
  store must be at this binary's version, else `migration_required`). The host's
  writes, and a command when no daemon serves the database
  (`transport::served_by` is false), apply; a command under a daemon requires,
  and exits 2 with "restart centurion serve" when the store is older. `centurion
  serve` brings the store to its version when it starts (`host::migrate_store`).
  A reader never creates, migrates or changes anything: a missing file means
  nothing was recorded; it reads `_centurion_migrations` without creating it,
  refuses a store with a version it does not know (`version_skew`) and reads an
  older store as it is, a table it lacks having nothing recorded (`get_plan`,
  `get_spec_version`, `get_spec_batch` and `spec_history` find nothing in a table
  that does not exist). The migrator
  reads the applied versions outside its transaction, so two first openers can
  collide: a failed run is retried once and accepted only when every migration
  then reads as applied. An applied version this binary does not know, or a
  script that changed after it was applied, is `version_skew` ("store written by
  a newer centurion"), and the file is left alone.
- **Identity.** Migration 0002 creates `store_identity`, one row: the engine
  database's resolved absolute path (`store::identity_of`), written by the first
  writer. A writer that finds another path is refused `store_mismatch`
  (exit 2) before it changes anything; a reader prints a warning and reads. It
  catches a `CENTURION_STORE` that points the daemon and the commands at
  different files. A moved or restored engine database needs its row edited by
  hand until an adopt step exists.
- **Records.** Migration 0001 creates `plans` and `plan_steps`, keyed by the
  engine's root run id as opaque text. `put_plan` writes a revision in one
  transaction: absent, it is inserted; with the same digest it is a no-op; with
  another digest it is `record_conflict`. `get_plan` reads the latest revision
  or a named one. Migration 0003 creates `gates`, `gate_answers` and
  `gate_settlements` and 0004 `steering_notes`
  ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md), proposed): a
  gate by (root run, opening run, gate key), its answer attempts by answer id
  (with a foreign key to the gate and `on delete cascade`, all inside this
  file), its outcome, and a note by id with a unique (root run, principal,
  request key). Migration 0005 creates `workspace_snapshots` (ADR-0095) and 0006
  the delivery records ([ADR-0096](adr/0096-delivery-records-in-the-store.md),
  proposed): `pull_requests` by (root run, writer run), `reviews` with their
  `review_findings` (foreign key, `on delete cascade`) and `decisions`, both by
  (root run, writer run, round). Migration 0007 creates `delivery_requests`
  (root run, writer run), the task and limits a delivery run was started with,
  written first by the conductor. Each has put, get and list functions in
  `centurion.store`. Migration 0008
  ([ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md), proposed)
  creates the spec record, four tables keyed by the root run id and the
  conductor run id (the run that asks the spec gate), both opaque text:
  `spec_versions`, `spec_batches`, `spec_comments` and `spec_answers`, and adds
  the request's spec revisions limit, `max_revisions`, to `delivery_requests`. Their
  foreign keys (comments to their batch, answers to a comment and to a version, and a
  batch to its gate, a row of `gates` named by `gate_run_id` and `gate_key`)
  stay inside Centurion's file; none reaches the engine's. The module holds the
  types and the bounds of a batch in one place (`spec_batch`, `validate`,
  `canonical`, `batch_id`) and the functions `put_spec_batch`, `put_spec_version`,
  `get_spec_version`, `get_spec_batch` and `spec_history`. Every write is an
  idempotent upsert: a batch's content is its canonical form, a version's is its
  path, blob, size, lines, text, the batch it answers and its answers, and
  timestamps are not content. The same content under its key is a no-op
  (`created` false), other content is `record_conflict`, and a root run holds at
  most 64 batches (`too_many_batches`). The store recomputes a batch's identifier
  from its content and refuses one that does not match; a version's answers are
  written in its transaction, exactly one for each comment of a batch that
  belongs to the same conductor. Each further kind of record needs its own
  table, migration and ADR.

- **Writing.** The `store.put` capability in `src/host/` writes it from a
  workflow ([spec](spec.md#centurions-store)); each call opens a connection of
  its own. A workflow writes a plan, a gate, a gate's outcome, and the delivery
  conductor's pull request, reviews and decisions; the answers and
  steering notes are the CLI's rows, and a workflow reads those with the
  `store.read` capability ([spec](spec.md#reading-the-store-from-a-workflow)),
  which opens a reader of its own and never changes the store. The environment variable `CENTURION_STORE` is read when
  `runtime_options` builds the capability, which also records the engine
  database's identity there.

- **Reading.** `centurion plan show` (`src/cmds/centurion/plan.cpp`) reads a
  revision for people, gates and Explorer. It applies `store::location` to the
  database path its handler receives and to `CENTURION_STORE`, opens the store
  with `open_reader` and prints through `display()`, or as the
  `centurion.plan.v1` JSON ([spec](spec.md#plan-show)). It never opens the
  engine's database or contacts a daemon, so daemon mode and local mode read the
  same file. `main.cpp` and the handler both start from the engine's database
  rule; a test checks that they agree. `centurion pr show`, `centurion review
  show` and `centurion request show` (`src/cmds/centurion/delivery_show.cpp`, ADR-0096) read the delivery
  records the same way, and list the writers instead of choosing when a root has
  more than one conductor run.

## The effect layers in flight

A workflow is deterministic Lua that calls activities. An activity may be Lua
that calls capabilities. Each capability call is checked against the run's
grants and recorded in the effect log
([spec](spec.md#effects-workflows-activities-and-capabilities)). Loop
shapes, policies and retries are composed in Lua, from a framework on top of
activities.

```mermaid
sequenceDiagram
    participant W as workflow (Lua, replayed)
    participant E as engine
    participant A as claude_call.lua (activity attempt)
    participant C as session.run (capability)
    participant L as effect log

    W->>E: call activity claude_call
    E->>A: start attempt 1
    A->>C: run the agent in a virtual terminal (call 1)
    Note over A,C: an activity can call exactly the capabilities its run was granted
    C->>L: record input and output
    C-->>A: result
    A-->>E: fails (retryable)
    E->>A: start attempt 2 (from the top)
    A->>C: call 1 again
    C-->>A: memoized result from attempt 1
    A-->>E: content blocks, usage, cost
    E-->>W: activity result (in workflow history)
```

The retry rules are in [spec.md](spec.md#lua-activities-and-retries) and
[ADR-0064](adr/0064-capability-call-retries-and-memoization.md).

## Where files live

[ADR-0066](adr/0066-where-lua-files-and-the-authoring-skills-live.md).

- **Centurion has a Lua library folder, flat:** one file per activity, with
  its eval beside it, for example `claude_call.lua` and `claude_call_eval.lua`.
  It is `lua/` at the repository root, and holds `check.lua` and `commit.lua` today.
- **An eval's data goes in a folder,** with one subfolder per eval for its
  recordings and case files, the way Go keeps fixtures in `testdata`:
  `testdata/<name>_eval/` (not final, and restructured later if it gets
  unwieldy).
- **Loops follow the same rule.**
- **A bundle uses the same layout** inside the bundle.
- **The loop authoring skills live in this repository, as a plugin folder.**

| Plugin role | Job | Boundary |
|---|---|---|
| [workflow-author](../plugins/centurion/agents/workflow-author.md) | Maps a spec to Lua, writes bundle manifests and records preflight results. | The caller owns submission and live execution. |
  They version with the Lua framework and the capability list.

The flat Lua library has `lua/check.lua` (the check activity), `lua/commit.lua` (the commit activity) and `lua/workflow.lua`
(the workflow library, [ADR-0088](adr/0088-the-workflow-library.md)); the rest is planned.
The authoring plugin lives under `plugins/centurion/`.

## centuriond and transport

`centuriond` is the engine's daemon composed with Centurion's activities
([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md) decision 7). A
loop runs in one of three places:

- in-process, in the `centurion` CLI;
- in an on-demand daemon the CLI starts, which retires after an idle
  cooldown;
- in a long-running daemon.

There is no gRPC. Callers reach a daemon over the engine's protocol: a Unix
socket, owner-only, length-prefixed JSON frames
([engine ADR-0014](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0014-shared-engine-daemon.md)).
New socket communication extends that protocol in the engine. The transport
and the on-demand lifecycle land in the engine first. The on-demand
lifecycle itself is left to a future engine ADR.

## The run-event stream

One run-event stream, built once, with two clients: a live TUI and a web run
page that a pull-request check links to
([ADR-0070](adr/0070-one-run-event-stream-with-two-clients.md)). A viewer is a
read-only subscriber. The local terminal client uses the engine C++ socket client
to read `run.get` for the overview and `run.follow` from its last sequence for
history. Explorer consumes those same operations. In the planned combined timeline, the stream weaves the workflow history and the effect
log into one timeline. Comparison views read the same history. Pushed
progress needs an engine piece ([Engine constraints](#engine-constraints)).

### Live terminal sessions

[ADR-0074](adr/0074-shared-live-terminal-views.md) defines the shared
read-only terminal feed. The host's in-memory registry binds each terminal
to its activity attempt. It rechecks run access for discovery and every
screen read, and stores only the latest bounded frame when the profile
allows screen content. Dropping the worker's registration removes the
terminal and its frame. The native headless launcher registers the owned
attempt after spawn and removes it after exit or cancellation. It publishes
rendered frames only through an explicit native projection and withdraws
a frame if the projection stops permitting it. The Claude print profile
supplies metadata only.

The shared feed handlers implement `terminal.list` and `terminal.snapshot`.
Discovery can filter by run and attempt. Snapshot reads return a revision
and omit the screen when it is withheld or unchanged. The opt-in local
service serves one private runtime's registry through a Unix socket inside
its evidence directory. It checks the peer UID and supplies the runtime's
fixed principal outside the request body. Each connection carries one
bounded newline-delimited JSON request and response. The TUI connects to
one socket or discovers private sockets in the immediate children of an
operator-selected evidence directory. It resolves an attach against that
list and reuses the selected runtime's access checks. The Colours runner
also serves read-only engine queries from that same runtime when live
terminals are enabled. Explorer uses its normal scoped run lookup on this
query socket before contacting the terminal feed. Both sockets close
when the invocation ends. `centurion colours inspect` reopens the private
evidence database on the same read-only query socket for retained history.
It does not recover or schedule attempts.

## Fan-out

Parallel tool calls and subagents run as engine child runs
([engine ADR-0015](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0015-child-workflows-and-fan-out.md)).
The tree child ceiling (64 by default, not yet configurable) is the limit to
watch.

## Tool calls from the daemon era

Centurion has durable tool calls, built in July 2026 for the user-facing
harness ([ADR-0020](adr/0020-durable-read-only-workspace-tool-boundary.md),
2026-07-16). They are thorough but narrow, and wired to the daemon. They are
at the tag `legacy/daemon-final`.

What exists at `b98cb4aa`:

- **One tool**, `workspace.read_file.v1`. `store::tool_effect_class` has one
  value, `idempotent_read`. (Activities have a separate, wider
  `activity_effect` enum.)
- **A full ledger:** tool definitions, logical tool calls and dispatch attempts
  (migrations 0011 to 0013), with call-key idempotency, argument and result
  hashes, and ambiguous attempts that fail closed.
- **Authority:** workspaces, grants and frozen tool snapshots per agent session
  (ADR-0020).
- **A C++ loop:** the model and tool loop is sequential and owned by the daemon.
- **A model client** speaking OpenAI chat-completions through CLIProxyAPI
  ([tech-spec.md §Model routing and failover](legacy/tech-spec.md#model-routing-and-failover),
  ADR-0025, ADR-0026).
- **A decision without code on `main`:**
  [ADR-0040](adr/0040-capability-gated-workspace-mutation-and-contained-execution.md)
  (accepted 2026-08-03) covers workspace mutation and contained execution. No
  write tool exists anywhere. Unmerged pull request #21 adds a host-native
  command runner, `command.exec` (contracts @1 and @2), as extension-registry
  activities allowlisted by the daemon's `command_policy`. It is not
  ADR-0040's contained exec tool: it requires no capability grant, takes its
  workspace from arguments, contains neither filesystem nor network access
  (network posture is recorded, not enforced), and classes process runs as
  `idempotent` or `reconcilable` rather than `opaque_effect`. See the
  [assessment](https://github.com/locusipse/product-workbench/blob/main/records/centurion/2026-12-05-pr-21-process-supervision.md). Only its
  supervisor came back, as the `src/libs/supervisor/` library under
  [ADR-0087](adr/0087-check-activity-and-process-exec-contract.md), behind the
  `process.exec` capability in `src/process/`.

What carries over: the tool definition shape (name, version, effect class,
capability, argument and result schemas, digest); the capability vocabulary and
handle-based containment of ADR-0020 and ADR-0040; and failing closed on an
effect whose completion cannot be proven, which the engine's effect-evidence
records already do for activities.

What changes:

- Each tool becomes an engine activity, so the engine's history is the tool
  ledger. A tool may be a Lua activity over capabilities: the read-file tool
  over the file-read capability.
- The loop moves from the daemon's C++ into Lua.
- Session, snapshot and grant tables are tied to the console and daemon,
  and retire with them ([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)).
  Grants come back on the run ([spec](spec.md#capabilities-and-grants)).
- The new content-block format needs a new model client or an adapter over the
  existing OpenAI-format one.

## Engine constraints

Constraints in centurion-engine that agent loops press on:

| Constraint | Effect on agent loops |
|---|---|
| Each evaluation issues one new durable command. Fan-out uses child runs ([ADR-0015](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0015-child-workflows-and-fan-out.md), `workflow.children` / `workflow.child`, `lua-5.5-v6`): at most 10,000 children per group, and a tree child ceiling of 64 by default, not yet configurable. | Parallel tool calls and subagents work as child runs. The open item is the tree ceiling, not missing fan-out. |
| Every evaluation replays the full history in a fresh Lua state, under a 4 MiB memory cap and about 1M instructions. These are fixed defaults, not consumer-settable. History rollover (`continue_as_new`) is a listed engine gap. | Loops with hundreds of turns and large transcripts get expensive. |
| Run budgets: at most 2^20 (1,048,576) attempts per run tree (default 16) and a 24-hour deadline cap ([ADR-0012](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0012-consumer-run-budgets.md)). (65,536 is the `activity_concurrency` bound, not the attempt ceiling.) | The deadline cap is shorter than a 24 to 48 hour job. |
| A Lua activity (engine [ADR-0031](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0031-lua-activities-over-capabilities.md), `lua-5.5-activity-v1`) runs in a fresh state per attempt with 64 MiB of memory and 100 million instructions by default, a host may set its own; its effect must be `idempotent`; the host registers it, a bundle can't carry one, and a remote worker doesn't serve one. | A Claude or Codex call fits the defaults; its prompt and transcript go through capabilities, not the Lua state. Centurion registers its Lua activities in its own binary. |
| The effect log ([ADR-0032](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0032-the-effect-log.md)) keeps one row per capability call, under a byte ceiling per run tree (64 MiB by default) and a retention the run sets at start. A finished call's value is reused from its record only when the capability marks the record as the value; otherwise it comes from memory, so after a restart such a call runs again, or, if it is a once call, counts as unclear. | Model calls are recorded in their redacted form, so a retry after a restart repeats a finished model call unless the activity has moved past it. |
| Heartbeats only renew an activity's lease. `evidence_publisher::publish_checkpoint` records progress durably, readable by polling; there is no push. `run history --follow` is not built, and ADR-0014 defers progress on the follow stream. | Confirmed missing: the live view needs an engine piece for pushed progress. |

Human gates have engine support: durable pause, resume and cancel; the
`workflow.interact` call and CLI `interaction list` / `answer`; signals
(`workflow.receive`, `lua-5.5-v9`); and durable timers (`lua-5.5-v8`).

The `gate` and `steer` commands (`src/cmds/centurion/gates.cpp`,
[ADR-0089](adr/0089-gates-steering-and-the-workspace-snapshot.md)) are thin over
what the engine has, and change nothing in it:

- A gate is a row of Centurion's store that `wf.gate` writes before it opens
  one engine `question` interaction whose prompt is the reference
  `centurion gate <key>` ([ADR-0094](adr/0094-gates-answers-and-steering-in-the-store.md)).
  `gate list` and `run watch` read the gates, their summaries and their outcomes
  from the store, and ask the engine only which gates are pending and which
  runs the principal owns; a gate is found by the run that opened it and by
  exact equality of the interaction's prompt with the reference, never by parsing
  a prompt. `gate list ROOT --recorded` reads the store alone, with no engine
  database, daemon or runtime, for a reader such as Explorer that has scoped the
  root already: a gate is `open` or `settled` there, and the engine's pending
  question is not asked. `gate approve|reject` writes an answer attempt (reason, principal)
  to the store, then answers the engine with only `{decision, interaction_id,
  answer_id}`; `wf.gate` reads the attempt back through `store.read`. A store
  that belongs to another engine database is refused for a write.
- They use the daemon's `interaction.list`, `run.get` and `interaction.answer`
  through `engine::client` when `transport::served_by` finds a daemon, and the
  runtime's interaction and workflow repositories in-process otherwise. The run
  tree is found by walking each pending interaction's run up its
  `parent_run_id`, so the daemon needs no tree operation. An answer carries a
  request key, so the request ledger holds the principal.
- `steer` checks that the run exists and is the principal's (through the daemon's
  `run.get` or the runtime), writes the note to Centurion's store under the run's
  root, addressed to the run, and then calls `runtime::signal` in this process
  with the payload `{note_id}` and the same request key: the engine has no
  `run.signal` operation on the wire, and carries the id and no text. Every
  action reaching a run through the daemon is R76, which this falls short of
  until the engine adds one. `wf.steering` drains the ids and reads the notes in
  one `store.read` call, which returns only a note addressed to the calling run.
- The engine's own `interaction answer` and `run signal` remain: they take any
  text for any interaction, so they are a way around the gate commands until the
  engine has a rule about which principal may take which action (R75).

`annotate` (`src/cmds/centurion/annotate.cpp`,
[ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md) section 6) is built
the same way and adds no table of its own: every reader (`show`, `add`, `list`,
`history`) reads Centurion's store through `store::open_reader`, which never
migrates, so none needs a daemon and none reads the engine's history or effect log.
`history --json` is the contract `centurion.spec.v1` that Explorer reads. `send` is a
second writer of the store: it finds the pending revise gate in the run tree as
`gate list` does (a gate row whose answers include `revise`, matched to the engine's
question by its reference), proves that it opened the host's store, writes the batch there
(naming the gate's row, not the engine's question) and answers the gate by interaction id.
A rerun decides what became of the send from the store's gate outcome (`revised`, settled
otherwise, `pending` or `unsettled`); the engine is asked only whether the gate's question
still waits, and an answer's text is never read. The reads of the run tree and the answer are
the `run_access` interface of the application module, which `gates.cpp` implements
over its daemon and in-process sources; it has no effect-log read. Drafts are a
client-local file per run.

`delivery start` (`src/cmds/centurion/delivery_start.cpp`,
[ADR-0091](adr/0091-the-delivery-chain.md) section 2) is `run start` with a
budget set per start: `bundle_start::budget_` in-process, the `budget` argument
of `run.start_bundle` through the daemon, both through the engine's own
per-start budget. It changes no runtime default and no engine code, so every
other start keeps the compiled budget.

The delivery conductor (`plugins/centurion/delivery/conductor`, ADR-0091 section 5)
is the root run of the chain. It is Lua over the workflow library and the host
module `centurion.delivery`: it starts each stage bundle as one owned child run
holding only that stage's capabilities (engine ADR-0030), asks the four gates
with `wf.gate`, reads `wf.changes` before each, drains `wf.steering()` between
stages, runs the person's acceptance checks and the spec commit through
`centurion.check@1` and `centurion.commit@1` in the root run's worktree, and
counts spend (the recorded cost of each stage) and the worst case of attempts and
child runs against its bounds. It makes no engine call of its own and changes
no engine behaviour; `workflow.complete` does not end the evaluation, so the chain
is a function that returns the run's result and the script completes with it.

Annotations on the spec and the revision loop are proposed in
[ADR-0092](adr/0092-spec-annotations-and-the-revision-loop.md) and built, with
Explorer's read-only view in centurion-explorer: Centurion's store holds the record. A person's
`centurion annotate send` writes a comment batch to it, bound to the gate's row by `gate_run_id` and
`gate_key`, and answers the gate with the batch's id alone, and the conductor records each spec version, with the answers that produced it, through
the `centurion.store-document@1` activity (capability `store.document`), which writes to the store before it completes; the engine
keeps only that call's result, a by-product that nothing reads, and no worktree file holds a
comment. At the `spec` gate the conductor's loop (`spec_gate` in its `main.lua`) reads the
batch from the store (`wf.spec_batch`), validates it against the gate's key that `wf.gate`
returned (`answer.key`), runs the revise stage (`agent.run` only), checks the answers and that only `spec_path`
changed between two snapshots, records the new version with the answers and asks the
gate again, within `max_revisions`.

## Parked designs

Not being built. Ideas recorded so far for **workflows in C++ and other
languages:** one native workflow interface where all time, randomness and
effects go through a context object, with the Lua runner as one
implementation; Lua is sandboxed while C++ workflow code is on the honour
system, and replay failing closed on divergence catches a workflow that reads a
clock or does I/O; a C ABI first, giving Python and any language with a C FFI a
way in; an ABI shaped as a state-machine step (the engine hands over the next
event and gets commands back), avoiding a coroutine suspended across a language
boundary; binding external libraries mostly in activities unless the library is
pure.

## Decisions

- [ADR-0058](adr/0058-centurion-consumes-centurion-engine.md): Centurion
  consumes centurion-engine; `centuriond` is rebuilt on it.
- [ADR-0059](adr/0059-model-calls-as-lua-activities-and-content-blocks.md),
  [ADR-0061](adr/0061-lua-evals-beside-the-code.md): model calls and evals
  (proposed).
- [ADR-0060](adr/0060-process-execution-and-clock-capabilities-and-replay.md)
  (accepted; its replay sections are withdrawn) and
  [ADR-0087](adr/0087-check-activity-and-process-exec-contract.md)
  (accepted): the `process.exec` and `clock` capabilities, and the
  `centurion.check@1` activity.
- [ADR-0062](adr/0062-no-vendor-agent-activity.md) to
  [ADR-0070](adr/0070-one-run-event-stream-with-two-clients.md): the
  substrate decisions of 2026-12-05 and 2026-12-06.
- [ADR-0071](adr/0071-the-session-capability-links-the-impulsor-library.md):
  the session capability over the impulsor library.
- [ADR-0072](adr/0072-whole-prompts-only-through-the-impulsor-capability.md):
  a whole prompt reaches a vendor's agent only through the impulsor-backed
  capability; supersedes ADR-0062.
- [ADR-0084](adr/0084-centurion-keeps-its-own-store.md): Centurion's own
  tables live in its own SQLite file and refer to engine objects by id only
  (accepted).
- [ADR-0085](adr/0085-the-agent-activity.md): the agent activity, headless
  Claude Code on any prompt in a run's worktree (accepted).
- ADRs from the retired daemon product that still bear on this design:
  [ADR-0020](adr/0020-durable-read-only-workspace-tool-boundary.md),
  [ADR-0040](adr/0040-capability-gated-workspace-mutation-and-contained-execution.md).
- The full index: [adr/README.md](adr/README.md).
- centurion-engine: [architecture](https://github.com/locusipse/centurion-engine/blob/main/docs/architecture.md),
  [extraction plan](https://github.com/locusipse/centurion-engine/blob/main/docs/extraction-plan.md),
  [use cases](https://github.com/locusipse/centurion-engine/blob/main/docs/use-cases.md),
  [ADRs](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/README.md).
