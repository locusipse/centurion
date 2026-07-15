# 0010 — Command-owned application layers

- Status: accepted
- Date: 2026-07-14

## Context

Centurion produces two applications with different responsibilities. The
`centuriond` daemon owns durable execution, recovery, workflow and agent
coordination, and service handling. The `centurion` terminal application owns
user interaction through commands, a REPL, and a TUI, but performs no workflow
execution itself. Both applications depend on reusable runtime substrates and
the shared wire contract.

The repository initially placed a public `centurion.engine` facade under
`src/lib`. Its documentation described it as consumable by both the daemon and
CLI, while its intended responsibilities were daemon initialization, shutdown,
and workflow/session orchestration. The facade remained an unwired stub; the
daemon instead composed the store, workers, and supervisors directly. Keeping
application-specific orchestration in the shared-library tree obscures the
daemon boundary and invites the CLI to bypass the service contract.

The same ownership question applies in the other direction: REPL parsing, TUI
state, rendering, completion, and terminal RPC adaptation are specific to the
terminal application and are not shared runtime facilities merely because they
are implemented as C++ modules.

## Decision

Command projects own their application layers. The daemon engine and its
service adapters live under `src/cmd/daemon`; CLI, REPL, and TUI application
modules live under `src/cmd/cli`. These modules may be separate private CMake
targets for build hygiene, but they are not reusable Centurion libraries and
must not be linked across command boundaries.

The daemon engine is the daemon-private composition root and application
facade. It owns runtime initialization and shutdown order and delegates durable
workflow, agent, activity, model, tool, and store operations to focused
substrate modules. Daemon transport handlers translate the shared wire contract
to daemon application operations. The daemon executable retains only process
concerns such as configuration ingress, signal handling, transport startup, and
engine lifetime.

The CLI and TUI are clients of the daemon. They may own client-side session
state, rendering, input parsing, command completion, and transport adaptation,
but they do not import the daemon engine, access its store, or execute workflows.
All workflow and model activity occurs behind the daemon service boundary.

`src/lib` is reserved for command-neutral substrates with a real reusable
consumer or a stable shared contract. Examples include coroutine primitives,
the wire protocol, configuration value types, persistence facilities, workflow
and Lua runtime mechanics, model-provider abstractions, and tool primitives.
Code is not promoted into `src/lib` for hypothetical future reuse. Shared
libraries must not depend on either command project.

The dependency direction is:

```text
src/cmd/cli    --> shared protocol and command-neutral substrates
src/cmd/daemon --> shared protocol and command-neutral substrates
src/lib        -/-> src/cmd/cli or src/cmd/daemon
src/cmd/cli    -/-> src/cmd/daemon
```

## Alternatives considered

- **Keep a public engine in `src/lib`.** Rejected because engine lifecycle and
  orchestration are daemon application policy, not a command-neutral substrate,
  and exposing them encourages an in-process execution path for the CLI.
- **Put all C++ modules in `src/lib`.** Rejected because language modularity does
  not imply architectural reuse; this would erase application ownership.
- **Share CLI/TUI application modules in anticipation of another frontend.**
  Rejected until a concrete command-neutral consumer establishes a smaller
  reusable abstraction. A future extraction must preserve the daemon-only
  execution boundary.
- **Let the CLI open the database or run workflows for local operation.**
  Rejected because it creates a second execution authority and bypasses daemon
  recovery, concurrency, authorization, and request-ledger invariants.

## Consequences

The source tree expresses deployment and authority boundaries directly. The
daemon has one obvious composition root, and every terminal interaction uses
the same daemon service path. REPL and TUI development cannot accidentally
acquire workflow-execution responsibilities through a shared engine library.

Some implementation modules that are internally reusable only within one
command will live below `src/cmd` or in command-private CMake targets. This is
intentional even if it produces more than one target in a command directory.
If a second legitimate consumer later appears, extraction into `src/lib`
requires identifying the command-neutral contract and preserving dependency
direction rather than moving the application facade wholesale.

The existing `src/lib/engine` stub must be removed or relocated during the
daemon composition-root implementation. Existing direct CLI store/service
composition must converge on the daemon protocol as that transport surface is
completed.
