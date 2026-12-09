# 0087 — The check activity and the process.exec and clock contracts

- Status: accepted
- Date: 2026-12-08
- Author: Claude Code agent, scoping delivery chain piece b at the owner's request
- Accepted-by: the owner
- Accepted-on: 2026-12-08
- Ratification: independent
- Ratification-evidence: the owner's instruction of 2026-12-08 to accept it as written, `env.secret` included, after [Centurion PR #85](https://github.com/locusipse/centurion/pull/85) proposed it

## Context

[ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md)
(accepted) decides that Centurion gets a `process.exec` capability, which runs
one granted command in a run's worktree, and a `clock` capability. It names
the fields in prose and leaves the contract open: the exact grant JSON, how
`argv[0]` is resolved, how a vendor agent is recognised, what the
supervisor does when the leader exits with members left, how a secret is
scrubbed, and which Lua activity wraps the capability for workflow authors.
Its section 3 (replay) and section 4 (recordings) are withdrawn, so this
ADR decides none of that.

Delivery chain piece b builds ADR-0060. Code that parses grants, spawns
processes and scrubs output depends on every one of these choices, and a
changed field name would rework the grant validator, the tests and the
authoring guidance. They are decided here, as proposed, before any code
depends on them.

What the surrounding decisions fix:

- Effects go through granted capabilities
  ([ADR-0063](0063-effects-reach-the-world-through-granted-capabilities.md),
  engine ADR-0030). Lua activities call capabilities
  (engine ADR-0031), and every capability call is recorded with its input and
  output (engine ADR-0032).
- A finished call is memoized, and a call that could change the world runs
  once unless the activity passes `again = true`
  ([ADR-0064](0064-capability-call-retries-and-memoization.md)).
- Credentials never enter Lua, and redaction happens at the capability
  boundary ([ADR-0065](0065-secrets-stay-out-of-lua-and-off-disk.md)).
- The Lua library folder is flat, one file per activity
  ([ADR-0066](0066-where-lua-files-and-the-authoring-skills-live.md)).
- Contained execution is [ADR-0040](0040-capability-gated-workspace-mutation-and-contained-execution.md)'s and has
  no code. `process.exec` is not a sandbox.
- The engine records a call's input verbatim (engine `capability.cpp`,
  the recording of `input_`), so a value placed in the input is written to
  disk. The engine has no libuv and no event loop of its own
  (engine `docs/dependencies.md`, "No libuv").

Two proposed ADRs touch this one and are not decided by it. ADR-0085, the
agent activity (branch `feat/agent-activity`), adds the first entry to the
general activity registry and creates a worktree per root run. ADR-0086,
resource ceilings on launched commands (branch `docs/adr-resource-ceilings`),
adds CPU and memory ceilings. This ADR leaves a place for the second and
takes the worktree from the grant, as the first leaves it.

## Decision

### 1. The Lua activity `centurion.check@1`

A Lua activity, surface `lua-5.5-activity-v1`, over `process.exec`. A
workflow author calls it to run a build or a test in the run's worktree.

- **Effect class:** `idempotent`.
- **Required capabilities** and the authorization list: exactly
  `["process.exec"]`. A run without a `process.exec` grant fails the attempt
  with `capability_not_granted` before Lua runs.
- **Limits:** `max_concurrent_attempts` 4; `memory_bytes_` 64 MiB.
- **Input:** the `process.exec` input (section 2) plus an optional `name`, a
  string of at most 128 bytes. The activity removes `name` before the call.
- **Body:** `capability.call("process.exec", input_without_name,
  {again = true})`. A failure is raised again as `{code, message, retryable}`
  unchanged, except `cancelled`, which is raised with `retryable = true`
  (section 7).
- **Output:** `{name, passed, exit_status, signal, timed_out, stdout,
  stderr}`. `passed` is `exit_status == 0 and not timed_out`. `stdout` and
  `stderr` have the shape in section 2. `name` is the input's `name`, or
  `null`.
- **Schemas.** The input and output are JSON Schema documents kept in the
  Lua source's descriptor, with `additionalProperties: false` on every
  object. The engine computes their digests when the activity is registered.
  The step that adds the activity pins those digests in a test, and a
  change to either schema is a new activity version (`centurion.check@2`).
- **A declaration that comes with the activity.** The activity passes
  `again = true`, so it declares every program in the grant safe to repeat.
  A bundle that grants `process.exec` and calls `centurion.check` states,
  by that pair, that each listed program may run twice. A program that must
  never repeat is not listed for a bundle that uses this activity; it is
  called through another activity that omits `again`. Authoring guidance
  says so.

A failing command is a value, not a failure: `passed = false` with the
output. A failure is raised only when the call itself could not run
(section 2, Failures).

### 2. The capability `process.exec`, version 1

Registered with default `once` and implementation `"real"`. Centurion
implements it against the engine's capability interface and runs the call
off the Lua home thread (section 5).

**Grant limits.** Unknown keys are refused with `invalid_grant`. The wrapped
grant policy checks them at root start and again on every call.

```json
{
  "worktree": "/abs/wt",
  "programs": ["/usr/bin/make"],
  "env": {
    "allow":  ["CC"],
    "pass":   ["PATH", "HOME"],
    "secret": ["NPM_TOKEN"]
  },
  "max_deadline_ms": 600000,
  "max_output_bytes": 1048576
}
```

- `worktree`: required. An absolute path to an existing directory, resolved
  with `realpath` on every call. A grant whose worktree resolves to a
  filesystem root is refused. The value is a string, or the object
  `{"root_run": true, "repository": "/abs/repo"}`, which names the worktree of
  the calling root run, resolved and checked on every call
  ([ADR-0091](0091-the-delivery-chain.md) section 1).
- `programs`: required, 1 to 64 entries. Each is an absolute path to an
  existing executable file.
- `env.allow`: names the call's input may set. `env.pass`: names copied from
  Centurion's own environment when set there. `env.secret`: see section 4.
  `env` and each of its keys are optional.
- `max_deadline_ms`: required, 1 to 86 400 000.
- `max_output_bytes`: required, 1 to 4 194 304, per stream, measured on the
  encoded text.

**Resolving `argv[0]`.** It is either an exact entry of `programs` or a bare
name equal to the basename of exactly one entry. It is never looked up in
`PATH`. No match is `program_not_granted`; a bare name matching several
entries is `program_not_granted` too, not a guess. The program that runs is
the `realpath` of the entry computed at call time and passed to `execve`;
`argv[0]` in the child stays as the input gave it.

**The vendor-agent rule (fail closed).** A grant is refused with
`invalid_grant` when any path component of an entry, or of its `realpath`,
is `claude`, `codex`, `claude-code`, `@anthropic-ai` or `@openai`, compared
without regard to case, or when the basename of either starts with
`claude-` or `codex-`. This covers a symlink named `claude`, the installed
`~/.local/share/claude/versions/<version>` and
`codex-aarch64-apple-darwin`. Those run through `session.run` only
([ADR-0072](0072-whole-prompts-only-through-the-impulsor-capability.md),
[ADR-0073](0073-bounded-impulsor-session-calls.md)). The rule is best
effort, not a proof: a renamed copy or a hard link of the binary, or a
granted interpreter such as `sh`, `node` or `python`, can still start one.
ADR-0060 accepts this ("not a sandbox"; grants are reviewed).

**Input.** Unknown keys are refused with `invalid_input`.

```json
{
  "argv": ["make", "test"],
  "cwd": ".",
  "env": {"CC": "clang"},
  "stdin": "text",
  "deadline_ms": 120000
}
```

- `argv`: 1 to 256 strings, none containing NUL, 256 KiB in total.
- `cwd`: relative, default `"."`. It is compared component by component
  inside `realpath(worktree)` after resolution, so `/wt2` is not inside
  `/wt`, a path with `..` or a symlink that leaves the worktree is
  `cwd_outside_worktree`, and an absolute path is refused. The parent opens
  the directory and the child calls `fchdir` on that descriptor. A small race
  remains between the `realpath` and the open. It is accepted under "not a
  sandbox" and recorded in the spec.
- `env`: names in `env.allow` only (else `env_not_granted`), 64 KiB in total.
- `stdin`: UTF-8, at most 1 MiB. Absent, the program reads `/dev/null`.
- `deadline_ms`: at most `max_deadline_ms` (else `deadline_over_ceiling`),
  default `max_deadline_ms`. The deadline in force is the shortest of the
  input's, the grant's ceiling and the time left in the attempt's own
  deadline.

**The environment.** There are no default variables. The child sees exactly
the names in `env.pass` that are set in Centurion's environment, plus the
names the input sets from `env.allow`. `HOME` is the host's and is passed
only if the grant lists it. This answers ADR-0060's open question: a build
normally lists `PATH`, `HOME`, `TMPDIR` and its compiler and cache
locations (`CC`, `CCACHE_DIR`), and a shared host `HOME` is accepted until a
per-run home is decided.

- A name matching `ANTHROPIC_*`, `CLAUDE_*`, `OPENAI_*` or `CODEX_*` is
  refused with `invalid_grant` in `pass`, `allow` and `secret` (the "no
  credentials, no vendor agents" rule of ADR-0060).
- `allow` and `pass` must not overlap, so a name is either copied from the
  host or set by the input.

**Output.** The value the activity sees and the recorded form have the same
shape.

```json
{
  "exit_status": 0,
  "signal": null,
  "timed_out": false,
  "stdout": {"text": "", "truncated": false, "lossy": false, "bytes": 0},
  "stderr": {"text": "", "truncated": false, "lossy": false, "bytes": 0}
}
```

- `exit_status` is an integer, or `null` when a signal ended the leader;
  `signal` is the number, or `null`.
- `text` is at most `max_output_bytes` of UTF-8. Cutting happens at a
  character boundary. Bytes that are not valid UTF-8 are replaced and
  `lossy` is `true`. A control-character-heavy stream keeps fewer raw bytes
  than the limit because the ceiling is on the encoded text. That is the
  intended trade: it bounds the recorded value and the Lua state.
- `bytes` is the number of raw bytes the program wrote, including those past
  the ceiling. Reading continues after the ceiling so that a program that
  fills its pipe does not block.
- A nonzero exit is a value, not a failure. `timed_out` is `true` when the
  deadline ended the call.
- When the leader exits while members of its group remain, the members are
  killed and the leader's status is reported. The call is not `timed_out`.

**Failures** are `{code, message, retryable}`, and every one has
`retryable = false`: `invalid_input`, `invalid_grant`,
`program_not_granted`, `cwd_outside_worktree`, `env_not_granted`,
`deadline_over_ceiling`, `spawn_failed`, `termination_unconfirmed`,
`supervisor_error` and `cancelled`. With the root-run worktree form
(ADR-0091 section 1) a call can also fail `worktree_missing` or
`worktree_mismatch`, neither retryable.

### 3. The capability `clock`, version 1

Default `run_again`. The grant's limits must be `{}` and the input must be
`{}`; anything else is `invalid_grant` or `invalid_input`. The output is
`{"wall_ms", "monotonic_ms"}`: UTC milliseconds since the epoch, and
`steady_clock` milliseconds. The monotonic reading is comparable only
within one process. A call that is memoized on a retry returns the earlier
reading, as ADR-0064 says of every finished call.

### 4. Secrets: appear by name only

ADR-0060 says the record form marks a configured secret by name only, and
also that the capability "injects none". This ADR reads them together and
names the tension.

- `env.secret` lists names. It is a subset of `env.pass` and disjoint from
  `env.allow`. A secret is therefore copied from the host's environment and
  never set from input, because the engine records the input verbatim and a
  secret in the input would reach the disk.
- The values of the secret names are scrubbed from both streams, as
  `[redacted:NAME]`, in the value the activity sees and in the record.
  Scrubbing runs on the raw bytes, before truncation and before encoding,
  with the end of each read held back so a secret split across two reads, or
  across the ceiling, is still found.
- A secret value shorter than 8 bytes fails the call with `invalid_grant`:
  a short value would match ordinary output and cannot be scrubbed with any
  meaning.
- This is a copy of a host variable into a child process the grant names. It
  is not an injection by Centurion of a credential it holds. The tension is
  real, and the alternative is no `secret` key in version 1, with every
  credential kept out. If the owner judges the key to break "injects none",
  it is dropped here and nothing else in this ADR changes. ADR-0065 governs
  any later broader form.

### 5. The supervisor

- **Process group.** The child is forked, then calls `setsid`, so it leads a
  new session and group. It resets every signal to default and clears the
  signal mask, closes every inherited descriptor, calls `fchdir` on the
  descriptor the parent opened, and `execve`s the call-time `realpath` with
  exactly the closed environment. `argv` and the environment are built
  before the fork, and the child makes only async-signal-safe calls. A spawn
  error returns to the parent on a close-on-exec pipe as `spawn_failed`.
- **Termination.** At the deadline, on a stop request, or when the leader
  exits with members left, the group gets SIGTERM, then SIGKILL after a grace
  of 5 seconds. The leader exiting with members left starts the sequence at
  once. SIGKILL repeats for at most 5 seconds more. A group still alive then
  fails the call with `termination_unconfirmed`. A pid that has been reaped
  is never signalled.
- **Pipes.** Once the group is gone, the pipes are drained for at most
  100 ms and closed, so a process that escaped cannot hold the call open.
  Writing to stdin is guarded against SIGPIPE, so a program that exits
  without reading its input is not an error.
- **A limit, recorded.** A process that calls `setsid` itself, or
  double-forks into a new group, leaves the group and survives. macOS has no
  subreaper to catch it. The spec records this. Contained execution
  (ADR-0040) is the fix.
- **Threading.** The supervisor polls with `poll()`, not libuv, which the
  engine does not have. Each call owns a thread executor. The call awaits
  `resume_on` it, runs the blocking supervisor there, then awaits
  `reschedule()` before it returns, as other capabilities that leave the
  home thread do. Nothing blocks `lua_home`.
- **Place for ADR-0086.** Between `fork` and `execve` a comment marks where
  resource ceilings would be applied. No limit is applied by this ADR.

### 6. Bounds

| What | Bound |
|---|---|
| stdin | 1 MiB |
| `argv` | 256 strings, 256 KiB in total |
| input `env` | 64 KiB in total |
| `max_output_bytes` | 1 to 4 MiB per stream, on the encoded text |
| `max_deadline_ms` | 1 to 86 400 000 |
| grace before SIGKILL | 5 s |
| SIGKILL repeats | 5 s at most |
| pipe drain after the group is gone | 100 ms |

### 7. Cancellation

`process.exec` returns `cancelled` with `retryable = false`. A `once` call
that was cancelled may have run, so it is never repeated automatically.
`centurion.check` re-raises it with `retryable = true`, because its own
declaration (section 1) says every granted program is safe to repeat.

### 8. Where the Lua file lives

`centurion.check@1` is a file in the flat Lua library folder of ADR-0066,
`lua/check.lua` at the repository root, embedded in the binary at build time.
ADR-0085 names no folder. If its layout differs at merge, the two are
reconciled then.

### Not decided here

Replay and recordings (ADR-0060 sections 3 and 4, withdrawn); CPU and memory
ceilings (ADR-0086); contained execution (ADR-0040). A static grant worktree
does not compose with per-run worktrees; ADR-0091 section 1 settles the
grant form that carries one.

## Alternatives considered

- **Look `argv[0]` up in `PATH`.** The host's `PATH` would decide what runs.
  An exact entry, or a basename unique among the entries, keeps the grant
  readable as the list of what can start.
- **Recognise a vendor agent by basename only.** A symlink named `build` that
  points into `claude/versions/` would pass. Checking every component of the
  entry and its `realpath` costs nothing and fails closed.
- **Default environment variables.** A fixed `PATH` and `HOME` would be
  convenient and wrong on a host with other layouts. Listing them in the
  grant is explicit and reviewed.
- **Set a secret from input.** The engine records input verbatim.
- **No `secret` key in version 1.** Safe and simple, at the cost of builds
  that need a token. Kept as the fallback in section 4.
- **A pty, or libuv, for the supervisor.** A check needs neither a terminal
  nor an event loop, and the engine has no libuv.
- **Kill only the leader when it exits.** A member holding the pipes would
  keep the call open, and a build's compiler children would outlive it.
- **A `checks` activity that wraps several commands.** One command per call
  keeps the record per command; a workflow runs several.
- **Raise `cancelled` as retryable from the capability.** A cancelled `once`
  call would repeat after it may have run.

## Consequences

- Workflow authors get one activity, `centurion.check@1`, for builds and
  tests, with a result that says whether the command passed.
- A bundle that grants `process.exec` and calls `centurion.check` declares
  each listed program safe to repeat. Grants are reviewed before a run is
  admitted, and this is part of that review.
- A granted command is trusted with the host, with its toolchains, network
  and file system. The spec says so where it describes grants.
- A process that escapes its group can outlive the call. This is recorded as
  a limit until contained execution exists.
- A static worktree in the grant does not follow a per-run worktree. The
  merge with the agent activity settles how the two meet.
- Piece b adds ADR-0087 and registers one activity and two capabilities in
  the general `centurion` command, with one added call in its `main.cpp`.
  The Colours runtimes and the host composition are unchanged.
- Authoring guidance in `plugins/centurion/` follows this ADR field for
  field, with an example bundle that the tests run.
- If `secret` is judged to break ADR-0060's "injects none", only section 4
  and the `secret` key change.

## References

- [ADR-0040](0040-capability-gated-workspace-mutation-and-contained-execution.md), contained execution.
- [ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md),
  the decision this ADR completes.
- [ADR-0063](0063-effects-reach-the-world-through-granted-capabilities.md),
  [ADR-0064](0064-capability-call-retries-and-memoization.md),
  [ADR-0065](0065-secrets-stay-out-of-lua-and-off-disk.md),
  [ADR-0066](0066-where-lua-files-and-the-authoring-skills-live.md).
- ADR-0085 (the agent activity, proposed, branch `feat/agent-activity`) and
  ADR-0086 (resource ceilings, proposed, branch
  `docs/adr-resource-ceilings`).
- centurion-engine ADR-0030, ADR-0031 and ADR-0032
  ([index](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)).
