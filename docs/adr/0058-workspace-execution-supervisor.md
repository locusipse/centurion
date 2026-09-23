# 0058 — The workspace execution supervisor, and what it does not contain

- Status: accepted
- Date: 2026-09-23
- Author: Claude Code agent, Centurion tasks 5795/5796/5797/5800
- Accepted-by: Claude Code agent, Centurion tasks 5795/5796/5797/5800
- Accepted-on: 2026-09-23
- Ratification: self

## Context

Centurion has no way to run an external program. Every capability that needs
one — the stock `command.exec` activity a consumer's workflow calls (task
6703), and the provider-process adapters above it — is blocked on the same
missing primitive.

Running a program on behalf of a workflow is the largest grant this daemon can
make. The workflow's Lua is host-installed rather than caller-supplied
(ADR-0047/0055), which bounds *who* chooses the command, but the primitive
itself decides what the child inherits, where it starts, and whether it can
outlive the call. Those properties are worth fixing in one place rather than
per caller.

## Decision

`centurion::exec::run` supervises exactly one child, synchronously, on a libuv
loop of its own. Its contract is as much about refusals as about behaviour.

### There is no shell, and no command string

The request carries an executable path and an argument vector. Nothing is
parsed, so quoting, globbing, redirection, `;` and backticks have no meaning —
they arrive at the child as literal argv entries. There is no code path that
constructs a command line, which is what makes "no injection" a structural
property rather than an escaping discipline.

### The executable is absolute, never searched

A relative name is refused. `PATH` is not consulted, so what runs cannot depend
on the daemon's environment or on a directory someone prepended to it. The
policy layer above (task 6703) narrows this further to an allowlist; this layer
guarantees only that the name resolves to nothing but itself.

### The environment is closed, and this is the strongest containment claim made

The child's environment is EXACTLY the entries the caller lists. libuv is given
a non-null `env`, so nothing is inherited: not the daemon's `PATH`, and not any
credential it holds — a bearer token in the daemon's environment is precisely
what must not reach a workflow's command. That is enforced by construction, and
it is the strongest statement this ADR makes about a *running* child.

### The working directory is pinned, and is NOT a filesystem boundary

The child starts in the workspace root. In the host-native topology it runs as
the daemon's uid and can write outside that root regardless of where it
started, so the pin is a convenience for the command and nothing more. This is
stated here, in the module header, and at the operator surface, because a
reader who assumes otherwise would be assuming containment that does not exist.
**No decision in this milestone delivers enforced filesystem confinement
host-native, and none should be read as doing so.**

### The child gets its own process group, and the group is what ends

The child is spawned detached, so it leads its own group. A deadline or a
cancellation signals the GROUP: `SIGTERM`, a bounded grace, then `SIGKILL`. A
command that spawned children of its own would otherwise leave them running
after the supervisor reported it finished — holding the workspace, and holding
the output pipes open.

### A command that ran and failed is a result, not a supervision error

A non-zero exit is an outcome with a status. Only a request that violates a
precondition, a child that could not be started, or the supervisor's own
machinery failing produce `std::expected`'s error side. Collapsing the two
would make "the tool said no" indistinguishable from "we could not run the
tool", and a caller retries those differently.

### The deadline disposition is distinct from a signal

A child the supervisor ended on its deadline reports `timed_out`, not
`signalled`, even though it died of a signal. "We stopped it" and "something
killed it" are different facts about the world.

## Consequences

- `command.exec` (task 6703) and the provider adapters can be built on a
  primitive whose refusals are already decided and tested.
- Output is captured to a per-stream byte ceiling and marked truncated past
  it, so a chatty command bounds the supervisor's memory rather than the
  other way round.
- What this does NOT yet do, and what later tasks in plan 1047 own: durable
  execution records (5794/6583), a per-workspace exclusive lease (5805),
  per-child resource ceilings (5799/6585), network policy (6586), telemetry
  and audit redaction (5808), and UTF-8 validation of captured output for
  `result_json` (5806). Each is additive to this contract; none weakens it.
