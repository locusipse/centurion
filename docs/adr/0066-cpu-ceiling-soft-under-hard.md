# 0066 — The CPU ceiling is a soft limit under a hard one, and binds only on Linux

- Status: accepted
- Date: 2026-09-25
- Author: Claude Code agent, Centurion plan 1047
- Accepted-by: Claude Code agent, Centurion plan 1047
- Accepted-on: 2026-09-25
- Ratification: self
- Supersedes: [0061](0061-per-child-resource-ceilings.md)

## Context

ADR-0061 applies every ceiling with the soft and hard limits equal, and states
as a consequence that "a command can no longer spin on CPU indefinitely inside
its deadline". The first Linux run of that code, a local `linux/arm64`
`release-gate`, showed that both statements need correcting:

- **Linux, soft equal to hard.** The kernel checks the hard limit before the
  soft one, so a child reaching its CPU ceiling is sent SIGKILL rather than
  SIGXCPU. The kill is real, but it cannot be told apart from any other
  SIGKILL, including the supervisor's own escalation, so the record cannot
  say why the child died.
- **macOS, any setting.** XNU sends SIGXCPU when the CPU limit is exceeded and
  never enforces the hard limit with a kill. A child that ignores SIGXCPU, as
  `trap '' XCPU` does, keeps running until the supervisor's deadline ends it.
  Measured with soft equal to hard as well as with the split below, so this
  gap did not come from this change.

## Decision

Everything ADR-0061 decided stands: the supervisor forks and execs itself; the
child inherits no descriptor; reaping is polled; a refused ceiling is recorded
and the command still runs; `RLIMIT_NPROC` is per real UID and `RLIMIT_AS` is
refused on macOS and opt-in everywhere; the defaults differ by workload kind.
Two things change.

### The CPU ceiling is the soft limit; the hard limit sits a grace above it

`RLIMIT_CPU` is set with `rlim_cur` at the requested ceiling and `rlim_max`
five CPU-seconds above it, saturating rather than overflowing. At the ceiling,
both kernels now send SIGXCPU, which names the cause. On Linux, a child that
ignores or handles SIGXCPU is killed with SIGKILL when it reaches the hard
limit, so the grace bounds how far it can outrun its ceiling. Descriptor and
process ceilings keep soft equal to hard: neither kernel signals at them,
since exceeding either makes the call fail.

A child may raise its own soft limit up to the hard limit. That is the same
five seconds the grace already allows, not a new escape.

### The CPU ceiling is a third ceiling weaker than it sounds

ADR-0061 listed two ceilings that are weaker than they sound. There are three:

- **`RLIMIT_CPU` binds only on Linux** against a child that ignores SIGXCPU.
  On macOS such a child is bounded by the deadline alone. `limits_` still
  reports the ceiling as applied there, which it was: the kernel accepted
  it. What differs is enforcement, and that is this ADR's to state, not
  something a per-execution record can observe.

## Consequences

- On Linux a runaway command is bounded by CPU time as well as wall time, and
  a CPU kill arrives as SIGXCPU unless the child refused it.
- On macOS the CPU ceiling stops a cooperative runaway, since SIGXCPU's default
  action terminates, but not a hostile one. Host-native macOS was already
  documented as weaker containment than a Linux deployment; this adds CPU to
  that list.
- `tests/exec/limits_tests.cpp` pins both behaviours with platform branches:
  SIGKILL well inside the deadline on Linux, `timed_out` on macOS. A kernel
  change on either side then fails a test instead of passing unnoticed.
