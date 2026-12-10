# 0094 — Gates, answers and steering notes in Centurion's store, and the store's read path

- Status: proposed
- Date: 2026-12-09
- Author: Claude Code agent, workspace delivery chain piece e
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

[ADR-0084](0084-centurion-keeps-its-own-store.md) (accepted) gave Centurion a
store of its own, and [ADR-0093](0093-centurions-store-and-the-plan-table.md)
(proposed) built it with the plan as its first table. The owner's rule of
2026-12-09 is that the engine and Centurion, the application layer, are firmly
separate: application data lives in Centurion's store, the engine carries
identifiers and opaque payloads, and every reader (the CLI, gates, Explorer)
reads the store. An activity result that lands in the effect log is a
by-product.

[ADR-0089](0089-gates-steering-and-the-workspace-snapshot.md) (proposed)
recorded three kinds of application data in the engine:

- a gate's name and summary, in the prompt of an engine interaction, found by
  a text prefix;
- a gate answer's reason and approver, in the interaction's answer text;
- a steering note's text and approver, in the payload of a signal.

All three are Centurion's data. This ADR moves them to the store, adds the
native capability `store.read` so a workflow can read what the CLI wrote, and
fixes the rules the store needs once several binaries and processes open it
(sections 0 and 1). The workspace snapshot is
[ADR-0095](0095-workspace-snapshots-in-the-store.md) and the delivery chain's
records are [ADR-0096](0096-delivery-records-in-the-store.md).

[ADR-0084](0084-centurion-keeps-its-own-store.md) rule 7 says each table needs
its own ADR. The nine tables of the three ADRs are split by feature, so each
table's decision is its own numbered section (open point 1).

No engine change is needed. The engine never learns the words plan, spec,
comment, annotation, model, prompt, token or tool: the interaction it holds
has a reference as its prompt, the signal carries an identifier, and the
capability names are `store.read`, `store.put` and `centurion.store-read@1`.

## Decision

### 0. Store discipline

[ADR-0093](0093-centurions-store-and-the-plan-table.md) section 2 has every
open run the migrator. That is safe with one binary. It is not safe once the
CLI, the daemon's host and Explorer open the same file, or once a serve process
that is older than the CLI keeps running.

- **Identity.** Migration `0002_store_identity` creates a table with one row:
  the realpath of the engine database the store belongs to. Every open compares
  it with the engine database it was told to serve. A writer that finds a
  different path is refused `store_mismatch` (exit 2). A reader prints a
  warning and reads. This catches a `CENTURION_STORE` that points the daemon,
  the CLI and Explorer at different files, and it gives `steer` the same
  same-store proof that `gate approve` gets from the gate row.
- **Readers never migrate.** A reader reads `_centurion_migrations`, refuses a
  store that has an applied version it does not know (`version_skew`, exit 2)
  and reads the tables that exist. A reader that meets an older store reads
  what it has; a table that is missing is "nothing recorded".
- **The host migrates at runtime start.** `runtime_options` runs the migrator
  once when the host starts, so a served database always has a current store.
- **A CLI writer migrates only when no daemon serves the database.** Otherwise
  it requires the store to be at its version and exits 2 with "restart
  centurion serve" when it is not. A running older serve is not surprised by a
  schema it does not know, and an updated CLI does not migrate under it.
- This amends [ADR-0093](0093-centurions-store-and-the-plan-table.md)
  section 2, "both run the migrator on every open", if accepted.

### 1. Common rules

- **Keys.** Every row is keyed by the root run id, the writer's run id taken
  from the call context, and a stable key. Neither id is ever taken from an
  input.
- **Idempotency.** The same canonical SHA-256 under a key is a no-op. Different
  content under a key is `record_conflict` (not retryable). Every write commits
  before success is reported.
- **Engine objects by id.** Rows hold opaque engine ids as text: no foreign
  key into the engine, no `ATTACH`, no engine table name.
- **Writers by kind.**

| Kind | Writer |
|---|---|
| `plan` ([ADR-0093](0093-centurions-store-and-the-plan-table.md)), `gate`, `gate_settlement`, and in [ADR-0096](0096-delivery-records-in-the-store.md) `delivery_request`, `pull_request`, `review`, `decision` | a workflow, through `store.put` |
| `gate_answer`, `steering_note` | the CLI, directly |
| `workspace_snapshot` | the workspace capability alone ([ADR-0095](0095-workspace-snapshots-in-the-store.md)) |

`store.put` refuses the CLI-only and capability-only kinds, so a workflow
cannot forge an answer, a note or a snapshot.

### 2. `store.read`

A native capability `store.read` version 1 (implementation
`store.read/sqlite@1`), file-origin admission like `store.put`, behind the
activity `centurion.store-read@1` (idempotent, effect policy `run_again`).

- **Grant** `{"capability": "store.read", "limits": {"records": [...]}}`, a
  non-empty list of readable kinds without repeats.
- **Input** `{record, keys}`, closed keys, 1 to 32 distinct keys of at most 192
  bytes. A gate answer's key is `<gate key>/<answer id>`, so two gates of one run
  can have answers with the same identifier; a note's key is its note id.
- **Result** `{record, run_id, items: [{key, sha256, value}], missing: [...]}`.
- **Scope** is the caller's root run. In addition `gate_answer` is limited to
  rows whose `gate_run_id` is the calling run, and `steering_note` to rows
  whose `target_run_id` is the calling run. A row outside the scope is
  reported as missing, never as forbidden, so a run cannot probe other runs.
- A store that belongs to another engine database is not read from a workflow:
  the call fails `store_mismatch`. A command reads such a store with a warning
  (section 0); a workflow acts on what it reads, so it fails closed.
- The result lands in history as a by-product. The store is the record.

### 3. Gates (migration `0003_gates`)

`gates(run_id, gate_run_id, gate_key, name, summary, answers_json,
opened_at_ms, sha256, PRIMARY KEY (run_id, gate_run_id, gate_key))`.

- `gate_key` is `phase-N.gate-M`, the workflow's own key for the gate.
  `name` is the gate name. `summary` is at most 16 KiB of UTF-8.
  `answers_json` lists the answers the gate accepts, such as `approve` and
  `reject`.
- `wf.gate` first writes the row through `store.put` under `<key>.record`.
  Only then does it open the engine interaction with the fixed reference
  prompt `centurion gate <key>`.
- A reader finds a gate by `run_id` equality plus exact equality of the
  interaction's prompt with the reference. It never parses a prompt.

### 4. Gate answers (in `0003_gates`)

`gate_answers(run_id, gate_run_id, gate_key, answer_id, interaction_id,
decision, reason, by_principal, answered_at_ms, sha256, PRIMARY KEY (run_id,
gate_run_id, gate_key, answer_id), FOREIGN KEY (run_id, gate_run_id, gate_key)
REFERENCES gates ON DELETE CASCADE)`. `decision` is one of the gate's
`answers_json`. `reason` is at most 8 KiB.

An answer is an attempt, not a single slot:

- `answer_id` is `sha256(principal, "\n", request key)` when `--key` is given,
  and a fresh UUID otherwise. A retry with the same key and the same content is
  a no-op. Other answers remain possible while the gate is pending, so a failed
  engine answer does not lock the gate against every later answer.
- **Order in the CLI** (`gate approve`, `gate reject`): open the store (the
  identity check of section 0); find the gate row; confirm in the engine, by
  the local pending list or the daemon's `interaction.list`, that the
  interaction with the reference prompt is pending and that the principal owns
  the run; write the answer row; then answer the engine with
  `{decision, interaction_id, answer_id}`.
- **A retry after the gate was answered.** An interaction id that is no longer
  pending is refused unless a request key was given. With a key the command
  passes the same answer to the engine without writing a row, so the engine
  replays the first answer under that key, and refuses any other: a retry of an
  answer that went through succeeds, and a stale id never lands on another
  gate.
- **In `wf.gate`**: it parses the decision from the engine answer, fail closed
  (control data: anything it cannot read is a rejection). When an `answer_id`
  is present it calls `store.read` under `<key>.answer` and uses the row only
  when its decision and interaction id match those of the engine answer. The
  reason and the approver come from the row, never from the engine answer.
- **The reason does not go back to the engine.** `wf.gate` returns the gate's
  `key` with the answer. A workflow that ends the run on a reject calls
  `wf.fail` with its code, the gate's key and the command that reads the reason
  (`centurion gate list RUN`), and never the reason: the engine stores the
  failure message and the run's log lines in its failure and completion record,
  which `run show` and Explorer display. The delivery conductor ends
  `spec_rejected`, `plan_rejected`, `pr_rejected` and `escalation_rejected` that
  way, and logs the decide stage's action and not its reason.

### 5. Gate settlements (in `0003_gates`)

`gate_settlements(run_id, gate_run_id, gate_key, answer_id, decision,
settled_at_ms, sha256, PRIMARY KEY as gates)`. `answer_id` is nullable.

`wf.gate` writes it through `store.put` under `<key>.settled`, after it has
parsed the answer. It is the record of the gate's outcome, for a raw engine
answer (`interaction answer` with no CLI) as well as a CLI one. `gate list`
takes the status of a gate from here.

### 6. Steering notes (migration `0004_steering_notes`)

`steering_notes(run_id, note_id, target_run_id, request_key, by_principal,
note, sent_at_ms, sha256, PRIMARY KEY (run_id, note_id), UNIQUE (run_id,
by_principal, request_key))`. `run_id` is the root. `note_id` is a fresh UUID.
`note` is at most 8 KiB.

- `centurion steer` checks that the run exists and that the principal owns it,
  and resolves its root. It writes the row. A retry with the same key and the
  same note returns the existing `note_id`. A different note under the same key
  is refused with exit 1 before any signal is sent. Then it signals
  `centurion.steer` with the payload `{note_id}` and the same request key.
- `wf.steering` drains signals under the unchanged keys, at most 32, and reads
  the ids they carry in one `store.read` under `<first key>.notes`, in the
  order received. A drain that received no id makes no call. A payload that is
  not an id (a raw text note, an id that is not a plain identifier of at most
  128 bytes), an id that repeats, and an id with no note addressed to the
  calling run are logged and skipped. The note is read for the run that drains:
  a note id delivered to another run of the tree is missing there. The limit of
  32 counts the signals taken, so a flood of payloads that are not ids does not
  lengthen a drain. `wf.steering` returns `{note, by_claimed, note_id}`.
- `centurion steer` checks the run through the daemon's `run.get` or the
  runtime before it opens the store, so a run that is unknown or not the
  principal's writes no row. A signal that fails after the row was written (an
  ended run) leaves the row, and a retry with the same key finds it.

### 7. Readers

- `centurion gate list [RUN] --json` has the format `centurion.gates.v1`:
  `{format, root_run_id, gates: [{run_id, key, name, summary, answers,
  opened_at_ms, status, interaction_id?, settlement?: {decision, reason?, by?,
  settled_at_ms}}], other_interactions: [{id, run_id, type}]}`. `status` is
  `pending`, `settled` or `closed`. The engine supplies the pending status, the
  interaction id and the ownership walk. The store supplies the rest. `closed`
  is neither pending nor settled: a gate that was answered and whose run has
  not resumed yet, or whose run ended before it settled.
  Interactions that are not gates are listed in `other_interactions`.
- **`centurion gate list ROOT --json --recorded`** is the store-only listing
  (a later amendment, if accepted; [ADR-0092](0092-spec-annotations-and-the-revision-loop.md)
  section 9 needs it for Explorer). It opens neither the engine's database, a
  daemon client nor a runtime. `ROOT` is a root run id used as is, as the key
  `gates.run_id`: a child run id lists nothing, and no walk resolves it. It prints
  `centurion.gates.v1` with `status` `open` or `settled` only (`open` means that
  no settlement is recorded; whether the engine still holds a question is not
  asked), no `interaction_id` and an empty `other_interactions`. A gate's `answers`
  include `revise` when the gate takes comments (ADR-0092 section 5), so a reader
  needs no prompt text. The identity check applies: a mismatch is a warning on
  stderr. An absent store file, or one older than `0003_gates`, lists nothing.
  Exit codes: 0 with an empty `gates` list when nothing is recorded (an absent
  file or a store older than `0003_gates` included), 1 when no store is
  configured, 2 for usage or version skew. Because it asks no engine, it carries no ownership walk: it is for
  a reader that has already scoped the root, as Explorer does (the same single-user
  reading as open point 3).
- `centurion run watch` reads the store the same way.
- Both keep the engine's ownership walk. The JSON shapes are contracts: a
  change is a new format value and an ADR.

Exit codes: 0 the run exists and its gates are listed, 1 no store configured,
the run not found (or not the principal's) or a read error, 2 usage, version
skew or store mismatch. A run with no recorded gate, and a store file that does
not exist yet, are a normal state, not a failure: the command prints no gate
line (JSON: `"gates": []`) and exits 0, so a script can poll a run until its
gates appear. This differs from `plan show`, `workspace history`, `pr show` and
`review show`, which fetch one record and exit 1 when it is not there.

### 8. Bounds

Each attempt has a 60 s timeout. A gate takes up to 3 attempts: record 1,
answer read 2 (counted only when an `answer_id` came back) and settlement 1.
The conductor reserves 4 per gate to be safe (`delivery.GATE_ATTEMPTS`). The
spec and plan stages include the gate that follows them in their bounds
(`stage_bounds` gives 5 + 4 and 6 + 4 before the drains below), and the escalate
and pr gates, which come at the end of a run, are held back from every stage's
bound together with the two reads that name the committed paths
(`delivery.HELD_ATTEMPTS`, 10). A drain that received ids takes 2 attempts: the
one `store.read`. The conductor drains before the spec, plan, build, review and
decide stages, so each of their bounds includes `delivery.STEER_ATTEMPTS` (2)
whether or not a note came, which makes `stage_bounds` give 11 (spec), 12
(plan), 26 for a build of two steps with one fix pass, 10 for a review of three
lenses, and 6 (decide). A failure ends the run `store_unavailable`, `record_conflict` or
`store_mismatch`.

> **Amended, if accepted:** [ADR-0096](0096-delivery-records-in-the-store.md) (proposed) adds one attempt for each review and
> decision record and for the pull request's record (`delivery.RECORD_ATTEMPTS`). `stage_bounds` then gives 11 for a review of
> three lenses and 7 (decide), and `HELD_ATTEMPTS` is 12: the two path reads, the two gates and the two records of the last
> stretch (an escalation's decision and the pull request). It also adds one for the record of the request that opens the run, in the
> spec stage's bound, which `stage_bounds` then gives as 12.

### 9. Visible changes

- Interaction prompts are references, not text.
- A raw `reject: why` loses its reason; its decision is still settled in the
  store.
- The failure message of a rejected gate holds no reason (section 4).
- A raw steer text payload is skipped.
- A bundle that gates needs `store.put` for `[gate, gate_settlement]` and
  `store.read` for `[gate_answer, steering_note]`.
- A script-run (not file-origin) workflow cannot gate, because `store.put` is
  file-origin only (open point 6).

## Alternatives rejected

- **Keep the answer in the engine's answer text.** It makes the history the
  record of who decided and why. The owner's rule forbids it.
- **One answer slot per gate.** A failed engine answer after the row was
  written would block every later answer. Attempts keyed by `answer_id` avoid
  it.
- **The CLI writes the gate row.** The workflow opens the gate and knows its
  key and summary. The CLI cannot know a gate that has not been opened.
- **Let `wf.gate` trust the engine answer's text.** The engine answer is
  control data only: the decision, and ids that point at the record.
- **Readers that migrate.** A reader of a newer store, or of a store served by
  an older daemon, would change it. Section 0 forbids it.

## Consequences

- A gate is recorded, answered and settled in Centurion's store. The engine
  holds a reference prompt, an answer of three fields, and the control flow.
- Several processes can share the store without migrating under one another,
  and a store that belongs to a different engine database is refused.
- A person can still answer a gate with the raw engine command. The decision
  counts; the reason does not.
- The delivery chain's attempt bounds grow (section 8), so real runs at the
  documented sizing may escalate earlier.
- An Explorer that reads `run.effects` and a prompt regex breaks until it
  reads `centurion gate list ROOT --json --recorded`, and joins it with the
  engine's pending interactions by run id and the exact reference
  `centurion gate <key>`. A gate that is open in the store while the engine
  holds no pending question for it is waiting for the run to resume.
- Moving or restoring the engine database to another path makes writers refuse
  `store_mismatch` until an adopt step, which is not built (open point 5).

## Open points

For the owner to decide before this ADR is accepted:

1. Three ADRs for nine tables, split by feature, against one ADR per table.
2. The CLI as a second writer: `gate_answer` and `steering_note` are written by
   the CLI, outside any workflow. The alternative is a daemon write operation.
3. Principal scoping of the store-only readers (`pr show`, `review show`,
   `workspace history`, `plan show`): with no engine reachable they are not
   scoped to a principal. That is acceptable on a single-user machine.
4. Dropping the gate text grammar (`[gate <name>] `) entirely, which this ADR
   does for readers and for `wf.gate`.
5. Store identity by engine database realpath: moving the database requires a
   manual fix (edit the identity row) until an adopt step exists.
6. Script-run workflows cannot gate, because `store.put` is file-origin only.
7. Piece f's rebuild: its spec migration becomes `0007`, "revise" moves into
   `answers_json`, `annotate send` reads gate rows, and its
   registrations are named without the boundary's words. **Resolved, if
   ADR-0092 is accepted,** by its section 4 (2026-12-09): the capability `store.document`
   (implementation `store.document/git@1`), the activity
   `centurion.store-document@1` (registration `store-document`) and the key
   template `phase-N.document-M`, from the names `spec.annotations`,
   `centurion.spec@1` and `phase-N.spec-M`. The spec migration is `0008`,
   after ADR-0096's `0007_delivery_requests`. `scripts/check-boundary.py` also
   scans activity-key templates. Dev stores that applied the old `0002` must be
   deleted.
8. How Explorer migrates from `run.effects` and the prompt regex to
   `gate list ROOT --json --recorded` and `workspace history` (ADR-0092
   section 9, ADR-0095 section 3). Explorer must run as the daemon's operating-system
   user, because the store's files are mode 0600.

Found by the boundary check (`scripts/check-boundary.py`, which runs in `make test`;
see [architecture](../architecture.md#boundary-with-the-engine)):

9. The check covers names, not opaque content. It finds no violation in the
   store, its migrations, the host's registrations, `lua/workflow.lua` or
   `src/cmds`. It also scans the delivery bundles' keys and group names
   (`plugins/centurion/delivery/**/main.lua`, `lua/delivery.lua`): the first
   argument of each activity, record, child-group, interaction and signal call,
   the child group names and the `*_BUNDLE`, `*_ACTIVITY`, `*_SIGNAL` and
   `*_PREFIX` constants. Those keys are neutral (`stage-N`, `commit.document`,
   `record-rN.store`). It cannot see what the engine holds as opaque JSON: the
   record kinds in a bundle's grant (`records: ["plan", ...]`), the `record` and
   `key` values inside each `store.put` and `store.read` input and the agent
   calls' prompts and models in their inputs. These are inputs and grants the
   engine stores without reading them, so they are by-products and not
   registrations; whether the owner wants the grant's record kinds to be opaque
   too (for example numbered or hashed) is open.
10. The delivery bundles are registered with the names
    `centurion-delivery-spec` and `centurion-delivery-plan` (installed beside the
    conductor), which the engine stores as bundle names. The check does not cover
    bundle names, which are the plugin's, not the host's. Renaming them is a
    plugin change with its own migration for installed bundles, left to the owner.
    The check scans the bundles' manifest names and the `centurion-delivery-*`
    names in the conductor and flags a new one with a boundary word; it accepts
    exactly these two by name until the owner rules.
11. The check is a set of line patterns, not a parser: it finds the registrations
    by the shapes the host and `workflow.lua` use today (`.name_ =`,
    `capability.call("...")`, the `*_ACTIVITY`, `*_BUNDLE`, `*_SIGNAL` and
    `*_PREFIX` constants, the string literals of a `workflow.*` call). A
    registration written in another shape escapes it until the pattern is
    extended; its self-test plants each shape it knows.
