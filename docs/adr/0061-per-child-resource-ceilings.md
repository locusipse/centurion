# 0061 — Per-child resource ceilings, and the fork/exec this required

- Status: superseded by 0066
- Date: 2026-09-23
- Author: Claude Code agent, Centurion tasks 5799/6585
- Accepted-by: Operator, Centurion tasks 5799/6585
- Accepted-on: 2026-09-23
- Ratification: independent
- Ratification-evidence: decision:1149

## Context

[ADR-0058](0058-workspace-execution-supervisor.md) bounds what a child is
STARTED with and how it is ENDED. It says nothing about what the child may
consume while running, so a command could spin forever on CPU, exhaust
descriptors, or fork until the host gave out — all within its deadline.

A resource ceiling has to be established between fork and exec. Before the
fork it would apply to the daemon; after the exec the child is already the
command and is no longer ours to constrain.

`uv_spawn` forks internally and exposes no window between the two.
`uv_process_options_t` has no rlimit field and no pre-exec callback, and
`posix_spawn` offers nothing either. Setting limits in the parent around the
spawn and restoring them afterwards was rejected: the daemon is multi-threaded,
so another thread allocating or spawning during that window would hit the
lowered ceiling. That is a race with the rest of the process, not a ceiling.

## Decision

### The supervisor forks and execs itself

`uv_spawn` is replaced by `fork` + `execve`, which is the only way to get the
pre-exec window. libuv still owns the loop, the pipes (adopted with
`uv_pipe_open`) and the timers.

**ADR-0058's contract is unchanged and is what proves this migration.** No
shell, no PATH search, a closed environment, a pinned working directory, its
own process group, deadline then bounded grace then SIGKILL — every one of
those is covered by cases that drive a real child, and they passed against the
rewrite without modification.

Between fork and exec the child calls only async-signal-safe functions. argv
and envp are built before the fork, and failures are reported as a value
through a close-on-exec pipe rather than as a formatted message, because
allocation and locking are not safe there.

### The child inherits no descriptor

`uv_spawn` closed descriptors above stderr for us, and the fork/exec path
would have lost that. The child now closes every descriptor except its own
pipes and the status pipe. A descriptor the daemon left open without
`FD_CLOEXEC` — a database file, a listening socket, a credential — would
otherwise be handed to a command that has no business holding it, and relying
on every opener in the process to have set `FD_CLOEXEC` is not a containment
boundary.

The sweep runs BEFORE the ceilings are applied. Lowering `RLIMIT_NOFILE` first
would shrink the range the sweep walks and leave descriptors above the new
ceiling open.

### Reaping is polled, not signalled

libuv's child handling went with `uv_spawn`. A SIGCHLD handler was rejected
because it reaches beyond this supervisor into whatever process embeds the
library, and a library has no business claiming a process-wide signal. A short
`waitpid(WNOHANG)` poll on the supervisor's own loop keeps the effect local,
and a blocking `waitpid` after the loop ends ensures no zombie outlives the
call.

### A refused ceiling is recorded, and the command still runs

Per operator decision: apply what the platform supports, record what it
refused, and proceed. A limit the request set is reported either way, because
"we did not ask" and "we asked and could not" are different facts about how
contained a child really was, and only the record can tell them apart later.

### Two ceilings that are weaker than they sound

Both are stated here rather than left for a reader to assume:

- **`RLIMIT_NPROC` is per REAL UID**, on Linux and macOS alike. It bounds every
  process that user runs, not this child's descendants. It blunts a fork bomb;
  it is not a per-child ceiling.
- **`RLIMIT_AS` is refused outright on macOS** with `EINVAL`, where `RLIMIT_AS`
  is an alias for `RLIMIT_RSS`. It is reported as not applied there. It is also
  **opt-in on every platform**, because address space is measured in mappings
  rather than in memory used, so a runtime that reserves a large arena up front
  dies under a limit that reads as generous.

### Defaults differ by workload kind

A `provider_agent` gets higher process and descriptor ceilings than a plain
command: spawning tools and holding many connections is its normal behaviour
rather than a symptom. They remain ceilings — higher, not absent. Neither kind
sets an address-space ceiling.

`workload_kind` is deliberately separate from the store's `command_kind`. The
two describe the same distinction for different purposes, and `centurion.exec`
must not depend on the store to run a process.

## Consequences

- A command can no longer spin on CPU indefinitely inside its deadline, and a
  runaway is bounded by descriptors and processes as well as by wall time.
- The supervisor owns its own spawn, so future pre-exec work — a `setuid`, a
  namespace, a seccomp filter — has somewhere to go. None of that is delivered
  here, and this ADR claims no filesystem confinement; ADR-0058's statement
  that the working directory is not a boundary still stands.
- Host-native macOS runs commands with weaker containment than a Linux
  deployment, visibly recorded per execution rather than assumed.
