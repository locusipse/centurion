# 0060 — The process-execution capability for commands in a run's worktree, and the clock

- Status: accepted
- Date: 2026-12-06
- Author: Claude Code agent, scoping the slice after engine ADR-0014 phase 3; revised 2026-12-08 by Claude at the owner's request
- Accepted-by: the owner
- Accepted-on: 2026-12-08
- Ratification: independent
- Ratification-evidence: the owner's instruction of 2026-12-08 to accept the revision proposed in [Centurion PR #81](https://github.com/locusipse/centurion/pull/81), after its changes were set out to him

**Revised before acceptance, 2026-12-08.** As first written, this ADR made
`process.exec` the way Claude and Codex were launched, and defined replay
from recordings of those launches. Those calls now run through the session
capability ([ADR-0071](0071-the-session-capability-links-the-impulsor-library.md),
[ADR-0073](0073-bounded-impulsor-session-calls.md)), and ADR-0071 lists
replay as not decided. This revision keeps what still holds: process
execution for ordinary commands, and the clock. Sections keep their numbers
so that references to them still land; §3 and §4 are withdrawn.

## Context

A run of the delivery chain works in a git worktree created for it, and
each build step must run its checks there: the build and the tests
([PRD R67, R70](https://github.com/locusipse/products/blob/main/centurion/prd.md#delivery-chain)).
Those are ordinary commands, such as `make` or a test runner. They are not
agent sessions and need no terminal, no model credentials and no recording
of a screen.

What is already decided:

- **Effects go through granted capabilities,** implemented in Centurion
  against the engine's interface
  ([ADR-0063](0063-effects-reach-the-world-through-granted-capabilities.md),
  engine ADR-0030).
- **Retries and memoization.** A finished capability call is memoized, and a
  call that could change the world defaults to running once
  ([ADR-0064](0064-capability-call-retries-and-memoization.md)).
- **Secrets.** Credentials never enter Lua, and redaction happens at the
  capability boundary ([ADR-0065](0065-secrets-stay-out-of-lua-and-off-disk.md)).
- **The effect log** records every capability call with its input and
  output (engine ADR-0032).
- **Agent sessions have their own capability.** `session.run` is separate
  from `process.exec` (ADR-0073), and a whole prompt reaches a vendor's
  agent only through it
  ([ADR-0072](0072-whole-prompts-only-through-the-impulsor-capability.md)).

Pull request #21 left a process supervisor
([assessment](https://github.com/locusipse/product-workbench/blob/main/records/centurion/2026-12-05-pr-21-process-supervision.md)).
It becomes this capability.

## Decision

### 1. `process.exec`

The process supervisor from pull request #21, re-landed as Centurion's
implementation of the engine's capability interface. It runs one command
and waits for it.

- **Where it runs.** In the run's worktree. The input may name a directory
  inside the worktree; a path that resolves outside it is refused. There is
  no fresh, empty directory: a check has to see the code it checks.
- **Input:** `argv`; `stdin`; `cwd`, relative to the worktree; `env`, names
  and values from the grant's allowlist; and a deadline.
- **Output:** exit status, stdout and stderr (bounded and encoded), and
  whether the deadline hit.
- **Containment,** from the supervisor: its own process group, the deadline
  (SIGTERM, then SIGKILL until the group is gone), a closed environment
  holding only the allowlisted variables, and signals reset before `exec`.
- **Grant limits:** `programs`, the executables a run may start; the
  worktree it is confined to; the environment allowlist; and ceilings on
  the deadline and on output bytes. The capability refuses anything outside
  the run's grant.
- **No vendor agents.** A grant never names a vendor agent's executable,
  such as `claude` or `codex`, and Centurion rejects a grant that does.
  Those run through `session.run` only (ADR-0072).
- **No credentials.** This capability injects none. If a later version
  does, ADR-0065 governs it.
- **The record form is bounded and redacted at the boundary.** The effect
  log gets the input and the bounded output. A variable the configuration
  marks secret appears by name only.
- **Default: once.** It could run any granted command. An activity whose
  command is safe to repeat, as a build or a test run normally is, passes
  `again = true`.

**This is not a sandbox.** The grant decides which program starts and
where. It does not limit what that program then does: a granted `make` runs
whatever the Makefile says, with the host's toolchains, network and file
system. Contained execution is ADR-0040's, and comes later. Until then the
protection is that the bundle and its grants are reviewed before the run is
admitted.

*To verify while building:* which variables a build needs in a closed
environment (`PATH`, `HOME`, compiler and cache locations), and whether a
shared `HOME` is acceptable or each run needs its own.

### 2. `clock`

- **Output:** wall time (UTC, milliseconds) and a monotonic reading.
- **Default: run again.** No grant limits.
- How long a capability call took comes from that call's own record, not
  from the clock. The clock serves activities that need the time itself.

### 3. Replay (withdrawn)

Not decided by this ADR. Replay as a substitute capability fed from
recorded calls was written for Claude and Codex calls made through
`process.exec`. How a recorded session fits the effect log, and what the
replay substitute is, are open in ADR-0071 and belong to the ADR that
settles them.

### 4. Recordings (withdrawn)

Not decided by this ADR, for the same reason. Where an eval's recordings
live is [ADR-0061](0061-lua-evals-beside-the-code.md)'s question, and that
ADR needs revising against §3's withdrawal before it is accepted.

### 5. Tests

A small scripted program, built with the tests, stands in for a command: it
exits with a chosen status, writes chosen output, sleeps past a deadline,
ignores SIGTERM, or starts a child that outlives it. It tests the
supervisor and the grant checks with no toolchain and no login. The grant
tests cover a program outside `programs`, a `cwd` outside the worktree, a
variable outside the allowlist, and a grant naming a vendor agent.

## Alternatives rejected

- **One capability for commands and agent sessions.** ADR-0073 made
  `session.run` its own capability, with its own grant. A session needs a
  terminal, a recording and vendor credentials; a check needs none of them.
- **A fresh, empty directory per call.** Right for a model call that must
  not see a repository; wrong for a check, which exists to run against one.
- **Waiting for a sandbox.** The delivery chain's build step needs checks
  now, and ADR-0040's contained execution has no code. Reviewed bundles and
  narrow grants are the control until it does.
- **A shell string instead of `argv`.** It would put quoting and expansion
  between the grant and what actually runs.

## Consequences

- The checks activity of the delivery chain can be built on this
  ([Centurion roadmap, delivery chain piece b](https://github.com/locusipse/products/blob/main/centurion/roadmap.md#delivery-chain)).
- A check's result is recorded like any capability call, so a failed build
  shows its output in the run.
- A granted command is trusted with the host. That is stated in the spec
  where grants are described, and it bounds what an unreviewed bundle may
  be given.
- [ADR-0059](0059-model-calls-as-lua-activities-and-content-blocks.md) and
  ADR-0061 still describe Claude and Codex calls over `process.exec` and
  replay from §3 and §4. Both need revising before they are accepted.
- The sandboxed exec tool (ADR-0040) can grow from this supervisor later.

## References

- [spec.md](../spec.md) (Capabilities and grants, The effect log, Secrets
  and retention), ADR-0063, ADR-0064, ADR-0065.
- [Assessment of pull request #21](https://github.com/locusipse/product-workbench/blob/main/records/centurion/2026-12-05-pr-21-process-supervision.md).
- ADR-0071, ADR-0072 and ADR-0073 (the session capability); ADR-0040
  (contained execution).
- centurion-engine: ADR-0030, ADR-0031 and ADR-0032
  ([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/README.md)).
