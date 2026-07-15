# Protocol Buffers

Canonical Protocol Buffer contracts for Centurion's embedded, local, and remote
APIs live here.

## Layout

```text
protos/
  centurion/
    v1/
      common.proto
      activity.proto
      workflow.proto
      run.proto
      console.proto
      health.proto
```

The package for the initial API is `centurion.v1`. Generated C++ sources are
build artifacts and do not belong in this source directory unless a later ADR
explicitly changes the generation policy.

## Compatibility rules

- Every enum begins with an `UNSPECIFIED = 0` value.
- Removed field numbers, field names, enum values, and enum names are reserved.
- Existing field meanings do not change within a versioned package.
- Breaking changes use a new versioned package.
- Mutating requests carry a client-generated idempotency key.
- Stream ordering is defined by durable event sequence, not delivery timing.

The first implementation slices include the common run, workflow, activity
event, health, and durable operator-console contracts required by the
durable-kernel walking skeleton.

## ConsoleService v1 contract

`centurion/v1/console.proto` adds `ConsoleService` without changing
`RunService`. Its unary lifecycle methods create, get, list, and idempotently
close an authorized console. `SubmitConsoleInput` accepts opaque UTF-8; the
daemon alone classifies it as a blank no-op, conversational turn, or daemon
command. `WatchConsole` replays committed entries strictly after the supplied
session-local sequence and then follows live commits unless `replay_only` is
set.

`GetConsoleCommandCatalog` is an additive read-only extension to the initial
six-method surface fixed by ADR-0012. It returns renderer-neutral command keys,
paths, usage, argument completions, mutation flags, and explicit availability
requirements from the same versioned daemon catalog used to parse submissions.
Clients render this metadata; they do not infer or execute command semantics.

`RefreshModels` is the additive authenticated mutation behind the catalog's
exact `/models refresh` command. Both surfaces invoke the daemon's shared
startup/manual refresh application service. The response reports one stable
snapshot identity, discovered/qualified/unqualified counts, completion time,
replay and admission readiness, plus only bounded redacted error category and
detail. `centurion.console.models_refresh = 1` and command-catalog version 2
negotiate support; clients only transport and render these outcomes.

Both shipped terminal adapters consume this contract through the same
CLI-private controller. For example:

```sh
centurion repl                    # create and attach to a durable console
centurion repl --session <uuidv7> # reconstruct and follow an existing console
centurion tui --session <uuidv7>  # same durable projection, full-screen view
```

The clients negotiate `centurion.console = 1` and the catalog version before
using the service. They reduce only committed `ConsoleEntry.sequence` values,
follow linked workflow progress with `RunService`, and submit every mutation
with a principal-scoped request ID. REPL/TUI focus, scroll, completion, input,
and terminal-mode state are deliberately absent from this wire contract.

Create, close, and submit put the client-generated UUIDv7 `request_id` at field
1. Request identity is scoped by the authenticated principal in the durable RPC
ledger. Authentication and principal identity are supplied by the transport or
embedded invocation context, never by a caller-controlled Protobuf field.
Console identifiers are not bearer capabilities: adapters authorize every get,
list, mutation, retry, and watch attachment, and list returns only visible
sessions.

`HealthService.Check` advertises negotiated feature versions in its additive
`capabilities` map. Console-aware daemons publish `centurion.console = 1` and
the supported `centurion.console.command_catalog` version. Absence means the
capability is unavailable; clients do not infer support from daemon version
text or from an unknown capability key.

Transcript content is a `google.protobuf.Struct` with no terminal styling.
Every watched entry carries its session and durable sequence. Optional turn and
repeated run-link projections associate an entry with its chat workflow or
daemon-command workflows; detailed workflow progress remains on
`RunService.WatchRun`. Blank input returns `NO_OP` with no entry. Accepted
submissions return committed input and, for commands that produce one, result
entries; those entries carry any created turn and run links. Unknown enum values
must never be interpreted as success, authority, or a known input
classification.

Adapters apply configured bounds to request and response bytes, title and input
UTF-8 bytes, page size, entry content, replay batches, and each watcher buffer
before persistence or unbounded allocation. Invalid identifiers, pages, input,
or cursors use `ERROR_CODE_INVALID_ARGUMENT`; unauthorized missing targets are
indistinguishable under the adapter's not-found policy; closed consoles use
`ERROR_CODE_FAILED_PRECONDITION`; active-turn and idempotency mismatches use
`ERROR_CODE_CONFLICT`; and exhausted size, page, replay, or watcher bounds use
`ERROR_CODE_RESOURCE_EXHAUSTED`. Cancellation, readiness, and unexpected
failures retain the common `CANCELLED`, `UNAVAILABLE`, and `INTERNAL` mappings.
Errors are returned through the transport's canonical status plus redacted
`ErrorDetail`; they are not successful response variants and never contain
credentials or uncommitted transcript content.

Field numbering groups stable identity and ordering before extensible
projections: session identity is field 1, entry identity/session/sequence are
fields 1–3, structured entry content is field 5, and optional turn and run-link
projections begin at fields 7–8. Future removals reserve both name and number.

## Validation

Format, lint, and compile the complete module descriptor with Buf:

```sh
buf format -w
buf lint
buf build
```

CI should also run `buf breaking` against the repository's main branch once the
initial contract is committed.

For a local additive-compatibility check against the tracked main branch:

```sh
buf breaking --against '.git#branch=origin/main'
```
