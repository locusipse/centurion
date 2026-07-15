# 0019 — Durable workflow interactions

- Status: accepted
- Date: 2026-07-15

## Context

A workflow may need a question, approval, or bounded choice from an operator
before it can continue. The operator can disconnect, the daemon can restart,
the workflow can replay from its frozen source, and multiple clients can race
an answer or an expiry decision. A live Lua stack, client-local prompt, or
transcript-only question cannot be the suspension or replay authority.

ADR-0001 requires new Lua host behavior to use a new engine-version key and
reconstruct durable waits by replay rather than serialized interpreter state.
ADR-0005 requires mutating service requests and their replayable outcomes to
share one authenticated writer transaction. ADR-0010 through ADR-0013 keep the
daemon authoritative, clients protocol-only, console mutations durable, and
selected context tied to authorized console lineage. ADR-0018 makes run
cancellation authoritative over pending interactions and prevents interaction
release while pause intent exists.

This decision freezes the normalized interaction entity, deterministic Lua
command, answer/expiry/cancellation transactions, query and authorization
rules, and compatibility boundary. The additive wire messages, field numbers,
generated-schema integration, and golden compatibility coverage have landed;
the migration, repositories, runtime services, transport dispatch, production
Lua host, and console execution remain unimplemented.

## Decision

### Normalized schema and invariants

The interaction migration adds one `interactions` table with these columns:

- `id`: canonical UUIDv7 interaction identity;
- `run_id`: required owning workflow run;
- `command_key`: required stable replay identity within the run;
- `activity_id`: optional requesting activity, constrained to the same run;
- `session_id`: optional requesting agent session, constrained through its
  activity to the same run;
- `interaction_version`: positive specification version, initially `1`;
- `interaction_type`: `question`, `approval`, or `choice`;
- `status`: `pending`, `answered`, `expired`, or `cancelled`;
- `prompt`: non-empty valid UTF-8 operator-facing text;
- `options_json`: nullable canonical choice array;
- `spec_json` and `spec_sha256`: canonical immutable versioned command input
  and its lowercase SHA-256;
- `response_json` and `response_sha256`: nullable canonical answered value and
  its lowercase SHA-256;
- `requested_event_sequence`: the owning run's `interaction.requested` event;
- `terminal_event_sequence`: nullable owning-run sequence for
  `interaction.answered`, `interaction.expired`, or `interaction.cancelled`;
- `requested_at`, `resolved_at`, and nullable `expires_at`: signed UTC epoch
  milliseconds.

The table enforces unique `(run_id, command_key)`, unique
`(run_id, requested_event_sequence)`, and a partial unique index allowing at
most one `pending` interaction per run. A terminal event sequence is unique
within its run when present. Immutable command identity, type, prompt, options,
specification, request sequence, and creation time never change after insert.

Status constraints are exact. `pending` has no response, response hash,
terminal sequence, or resolution time. `answered` has all four. `expired` and
`cancelled` have a terminal sequence and resolution time but no response or
response hash. `expires_at` is null or is the exact absolute deadline supplied
by the frozen command; the daemon never rewrites it relative to restart time.
An answered, expired, or cancelled row never changes status.

The migration adds these indexes:

- `(run_id, status, requested_at, id)` for run-local and console-lineage pages;
- `(status, requested_at, id, run_id)` for stable pending pages; and
- a partial `(expires_at, id)` index for pending rows with a deadline.

`workflow_events` gains nullable `interaction_id`, constrained to an
interaction owned by the event's run. Interaction event payloads are versioned
and contain identifiers, type, deadline, and content hashes, not prompt,
choices, or response content. SQLite constraints and repository transactions
enforce the cross-row invariants; opaque serialized Protobuf messages are not
stored.

These are target-schema commitments. Acceptance of this ADR does not change the
database, and the table remains design-only until its reversible migration and
up/down/reapply tests land.

### Version 1 interaction envelope and bounds

`interaction_version = 1` accepts canonical JSON with exactly these semantic
fields: `version`, `type`, `prompt`, optional `options`, and optional
`expires_at`. Unknown fields are rejected rather than silently omitted from
the replay hash. Canonicalization sorts object keys recursively, preserves
array order and scalar type, validates UTF-8, and hashes the canonical bytes.

The fixed version-1 ceilings are:

- command keys: 1–256 UTF-8 bytes;
- canonical interaction specification: at most 64 KiB;
- prompt: 1–16 KiB of UTF-8;
- choice count: 1–64;
- each choice: a unique non-empty UTF-8 string of at most 1 KiB; and
- canonical response JSON: a non-empty UTF-8 string value whose decoded text
  and encoded JSON are each at most 16 KiB.

`question` and `approval` require absent `options`. A question accepts any
bounded non-empty string response without trimming or normalization. Approval
accepts exactly `approve` or `reject`, case-sensitively. A choice requires the
bounded array and accepts exactly one listed string. In this slice the console
joins repeated answer tokens with one U+0020 and submits that text; the daemon
encodes and persists one JSON string. Arbitrary JSON answers, multi-select,
free-form choice objects, relative deadlines, localization policy, and custom
approval vocabularies require a later interaction version.

Invalid shape, size, UTF-8, type, options, deadline representation, or response
is a stable bounded `invalid_argument` or `resource_exhausted` result before a
new interaction or answer is committed. Operator content is untrusted display
data; REPL and TUI render it through their existing control-character, bidi,
UTF-8, and size-safety rules.

### Frozen Lua host and deterministic command history

The existing `lua-5.5` and `lua-5.5-v1` registrations remain immutable.
Introduce `engine_version = "lua-5.5-v2"`, containing the complete v1 surface
plus:

```text
workflow.interact(command_key, interaction_json)
```

The host validates and canonicalizes version-1 input inside the bounded Lua/C++
boundary. It does not expose time, randomness, environment, filesystem,
network, credentials, console identity, principal identity, or database access
to Lua. An absolute `expires_at` is command data, not an observation of the
daemon clock.

On first encounter, the evaluator returns one typed interaction command to the
workflow worker and terminates its fresh Lua evaluation with the same internal
durable-command mechanism used by ADR-0001. One non-suspending writer
transaction:

1. verifies that the run is `running`, the evaluator's expected run sequence
   and control generation still match, and no pending interaction exists;
2. allocates an independent UUIDv7 interaction and event identity;
3. inserts the immutable interaction row;
4. appends `interaction.requested` with the command key and interaction ID;
5. advances `workflow_runs.last_event_sequence`, increments `replay_count`, and
   changes the run to `waiting_user`; and
6. commits before publishing a notification or returning from the worker.

No activity row is required for this host call and no Lua or C++ coroutine frame
survives the wait. The optional activity/session columns support a future
trusted daemon producer but do not let Lua choose those identities.

Interaction commands participate in the same unified workflow command order as
activity and child commands. Replay compares the next command event and row by
event position, command key, interaction version/type, canonical specification,
specification hash, prompt, choices, and deadline. Matching pending history
reproduces the wait. Matching answered history returns the exact stored
`response_json` bytes as a Lua string. Matching expired history produces the
stable `interaction_expired` workflow result; matching cancelled history
produces `interaction_cancelled`. Missing, additional, reordered, or changed
interaction history atomically appends `workflow.nondeterministic`, terminally
marks the run `nondeterministic`, and creates no interaction, answer, or effect.

### Query, pagination, and authorization

Add a typed `InteractionService` with read-only `ListInteractions` and mutating
`AnswerInteraction`. Console commands call the same daemon application
operations; they do not query SQLite or interpret interaction state in the
client.

`ListInteractions` requires a canonical selected `console_session_id`, defaults
to `pending`, and permits an explicit bounded status filter. It proves the
authenticated principal can read the console and returns only interactions
whose run is joined through that console's `console_run_links`. Missing and
unauthorized consoles or targets are indistinguishable. Broader
principal-owned-run administration is a separate authorization surface.

Pages order by `(requested_at, id)` ascending, default to 50 items, and reject a
page size above 100. The opaque continuation token binds the selected console,
normalized status filter, and last ordering tuple. A token for another console
or filter, malformed token, stale/removed boundary, or beyond-end boundary
fails explicitly without falling forward to live state or revealing a foreign
row. An authorized empty page is successful. Items are never truncated to fit
a result; callers continue with the token.

List responses expose the interaction ID, owning run ID, type, status, bounded
prompt, choices, request time, and expiry. A response value is returned only
for an authorized answered row and is omitted by the default pending page.
Specification hashes, internal session/activity identities, request-ledger
keys, and diagnostic fields are not operator list content.

### Exactly-once answer and run release

`AnswerInteraction` carries UUIDv7 `request_id`, canonical
`console_session_id`, canonical `interaction_id`, one bounded UTF-8 answer
string, and optional `expected_run_sequence`. The transport authenticates
first. The daemon application operation canonicalizes the semantic request and
then runs one serialized non-suspending writer transaction that:

1. admits or replays ADR-0005's `(principal, request_id)` ledger outcome;
2. rechecks current authorization and proves selected-console lineage to the
   interaction's owning run;
3. loads the interaction and owning run and validates the expected sequence;
4. requires a `pending` interaction and an owning run in `waiting_user` with no
   pause or cancellation intent;
5. validates and canonicalizes the answer against the frozen type and choices;
6. writes the immutable response/hash, `answered` status, and resolution time;
7. appends exactly one `interaction.answered` event, stores its sequence,
   advances the run cursor, and changes the run to `runnable`;
8. records a completed normalized ledger outcome referencing the interaction;
   and
9. commits before waking the workflow supervisor, notifying followers, or
   serializing a response.

The event and run release are one fact: there is no separate uncommitted wake
event. No transaction spans a coroutine suspension, Lua replay, transport
write, client rendering, or external effect. Failure at any point before commit
rolls back ledger, response, event, cursor, and run projection together. A
failure after commit replays the completed interaction outcome and never
answers or releases twice.

An exact request-ID retry with the same semantic request reconstructs its
original success or stable redacted failure after reauthorization. Reusing the
request ID with a different operation or payload conflicts. A new request ID
submitting the identical canonical response to an already answered interaction
returns the achieved response without another event or run transition and
records a ledger outcome referencing that row; a different response conflicts.
This achieved-state check precedes expected-sequence comparison. Expired or
cancelled interactions are failed preconditions. Missing, foreign, and
unlinked identifiers return the same not-found outcome.

### Expiry, cancellation, and recovery

The daemon owns expiry. It scans the pending-expiry index using its injected UTC
clock. For each due row, one conditional writer transaction changes `pending`
to `expired`, records resolution time, appends exactly one
`interaction.expired` event, and stores the terminal sequence. If the run is
`waiting_user` with no ADR-0018 control intent, that transaction also makes it
`runnable`; otherwise the terminal interaction remains recorded and the
control operation owns later release. Commit precedes supervisor wake. Racing
answer, expiry, and cancellation are serialized; exactly one terminal
interaction status wins.

ADR-0018 run cancellation changes every pending owned interaction to
`cancelled`, records its terminal time and `interaction.cancelled` event in the
specified deterministic cancellation order, and terminally cancels the run in
the same tree transaction. Answered and expired rows are immutable. Pause does
not answer, expire, or cancel an interaction. It prevents answer-driven run
release; an answer submitted after pause intent loses writer ordering with a
failed precondition, while an answer committed first may be followed by an
ordinary pause of the now-runnable run.

Before normal runnable admission, startup recovery scans pending interactions
and verifies that each has one matching requested event and an owning
`waiting_user` or ADR-0018-controlled run. It expires due rows through the same
conditional operation, leaves future/no-deadline rows waiting, and fails closed
on missing, duplicate, cross-run, or projection-conflicting lineage. Answered,
expired, and cancelled rows are replay authorities and are never reopened.
Recovery reconstructs no Lua stack, client selection, request, or notification
buffer. A crash before creation or answer commit leaves no partial row; a crash
after commit requires only ordinary history replay and post-commit wake-up.

### Security, redaction, and compatibility

Prompts, choices, and answers are authoritative operator/workflow content. They
are stored only in the normalized interaction row, returned only through an
authorized read or workflow replay, never copied into logs or error messages,
and represented in events by bounded metadata and hashes. Errors are stable,
bounded, and redact foreign identifiers, prior answers, choices, prompt text,
request hashes, credentials, and raw Lua diagnostics. The request ledger is an
idempotency mechanism, not an authorization cache; every delivery is
reauthorized.

The implementing wire change is additive in `centurion.v1`. New service,
messages, fields, and enum values use new numbers; enums begin with
`UNSPECIFIED = 0`; removed numbers and names are reserved; unknown fields and
values never grant authority or imply success. Existing run, console, and Lua
engine versions keep their meanings. A change to interaction identity, response
validation, event order, suspension/replay, authorization, or atomic release
requires a new ADR and, when wire-incompatible, a new package or interaction
version.

Health advertises `centurion.interactions = 1`, and the command catalog enables
interaction list/answer only when the migration, repository, `lua-5.5-v2`
producer, recovery/expiry loop, application service, typed adapter, and safe
client rendering are executable. Catalog and capability versions change
together. Merely accepting this ADR or registering a host symbol does not make
the feature available. Compatibility gates include Buf format/lint/breaking,
golden field-number and engine-surface fixtures, migration up/down/reapply,
embedded/socket parity, and old-client tests.

## Alternatives considered

- **Persist a client-local prompt or transcript entry only.** Rejected because
  neither is the workflow command/replay authority and either disappears or can
  diverge across clients.
- **Serialize the waiting Lua state.** Rejected because interpreter state is
  not a stable compatibility or recovery artifact.
- **Model interaction as an external activity.** Rejected for this host because
  waiting for an authorized operator is a normalized workflow command with no
  external effect, lease, worker, retry, or reconciliation policy.
- **Expand `lua-5.5-v1` in place.** Rejected because global availability is
  observable workflow behavior for already-frozen definitions.
- **Commit the answer and runnable projection separately.** Rejected because a
  crash could expose an answered interaction whose workflow remains stranded,
  or rerun a workflow without its authoritative answer.
- **Allow arbitrary JSON answers initially.** Rejected because the console
  grammar and validation policy are intentionally bounded to one JSON string;
  richer typed answers need a later interaction version.
- **Authorize by interaction ID or principal-owned runs generally.** Rejected
  because console operations are scoped to selected durable console lineage
  and must not become an existence oracle or broader administration surface.

## Consequences

One normalized row and ordered workflow history explain every pending and
terminal interaction. Lua waits without live state, an answer and eligible run
release commit exactly once, and restart can converge creation, answer, expiry,
or cancellation without client ownership.

The interaction wire messages, field numbers, generated-schema integration,
and golden compatibility checks are implemented. The interaction migration,
store/repository, production Lua producer, expiry/recovery, runtime service and
transport dispatch, console commands, capability advertisement, and
deterministic fault tests remain later work. Required coverage includes
matching and mismatched replay, empty and paginated pending lists, all response
validators, identical and conflicting retries, answer/expiry/cancel races,
pause ordering, every transaction fault boundary, restart, foreign lineage,
redaction and rendering, engine-version preservation, and old-client
compatibility. This ADR closes no implementation milestone and does not close
GAP-002, GAP-007, GAP-013, or any other gap.
