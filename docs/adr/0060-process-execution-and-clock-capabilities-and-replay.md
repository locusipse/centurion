# 0060 — The process-execution and clock capabilities, and replay from recorded calls

- Status: proposed
- Date: 2026-12-06
- Author: Claude Code agent, scoping the slice after engine ADR-0014 phase 3
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

[direction.md](../direction.md) settles the first capabilities. For the
Claude and Codex slice they are process execution, to launch the CLIs, and
clock, to measure latency. Credentials stay inside process execution, and
nothing else stays in C++ (Capabilities and grants, decided 2026-12-06).
Every Centurion capability is implemented in Centurion, against the engine's
interface (engine ADR-0030,
[proposed](https://github.com/locumipsum/centurion-engine/pull/93)).

It also settles:

- **The retry defaults.** Process execution defaults to once, and the Claude
  and Codex activities mark their calls as fine to run again (Lua activities
  and retries).
- **Secrets.** Credentials never enter Lua, and redaction happens at the
  capability boundary, before anything is written (Secrets and retention).
- **Where evals get their responses.** They run against recorded responses by
  default, and live only on request (Evals, "When evals run").
- **The effect log.** Every capability call is recorded with its input and
  output (The effect log).

Pull request #21 left a process supervisor, credential references and
redaction, a version probe and a fixture vendor
([assessment](../assessments/2026-12-05-pr-21-process-supervision.md)).
An earlier draft of this ADR, in the same pull request, used the supervisor
inside a native model-call activity. It also had a `replay` backend that
read committed recordings keyed by the model request. Under the owner's
design the supervisor becomes the `process.exec` capability, and the
backends become Lua ([ADR-0059](0059-model-calls-as-lua-activities-and-content-blocks.md)).
So replay has to be reconciled with the effect log, which already records
every capability call.

## Decision

### 1. `process.exec`

The process supervisor from pull request #21, re-landed as Centurion's
implementation of the engine's capability interface.

- **Input:** `argv`; `stdin`; `files`, named inputs written into the working
  directory before the run (for example Codex's `--output-schema` file);
  `env`, names and values from the allowlist below; and a deadline. The
  working directory is not an input. The capability creates a fresh, empty
  one per call, with its own HOME and TMPDIR, and removes it afterwards, so
  the CLI sees no repository, settings, skills, MCP servers or hooks.
- **Output:** exit status, stdout, stderr (bounded and encoded), whether the
  deadline hit, and the program's version from a probe cached per process.
- **Containment,** from the supervisor: its own process group, the deadline
  (SIGTERM, then SIGKILL until the group is gone), a closed environment, and
  signals reset before `exec`.
- **Grant limits:** `programs`, the executables a run may start (`["claude",
  "codex"]` for this slice); and ceilings on the deadline and output bytes.
  The capability refuses anything outside the run's grant.
- **Credentials are injected by the capability,** never passed in its input.
  A credential reference in Centurion's configuration names, for each
  program, the secret and the environment variable to set. Lua never sees the
  value. `ANTHROPIC_API_KEY` and `OPENAI_API_KEY` are never passed unless the
  configuration opts into API billing, so a subscription call can't quietly
  bill at API rates. *To verify while building:* how each CLI accepts a
  subscription login without its usual HOME, for example Claude Code's
  long-lived token from `claude setup-token`.
- **The record form is redacted at the boundary.** The capability returns the
  real output to Lua and, for the effect log, a copy with every injected
  credential value scrubbed from stdout and stderr. Injected variables appear
  by name only.
- **Default: once.** It could run any command. The Claude and Codex
  activities pass `again = true`.

### 2. `clock`

- **Output:** wall time (UTC, milliseconds) and a monotonic reading.
- **Default: run again.** No grant limits.
- Model-call latency is not measured with it: it comes from the
  `process.exec` call's own record ([ADR-0059](0059-model-calls-as-lua-activities-and-content-blocks.md)
  §4). The clock serves activities that need the time itself.

### 3. Replay is a substitute capability, fed from recorded calls

- **Replay happens at the capability, not at the model call.** For an eval
  run, Centurion registers a replay `process.exec` in place of the real one
  (engine ADR-0030 §3). It answers each call from a recording, and runs
  nothing. The activity's Lua still runs in full, so argument building,
  parsing and usage extraction are exercised on every eval, at no cost.
- **A recording is a recorded capability call,** in the shape of an
  effect-log row: the capability, its input digest and recorded input, and
  its recorded output and timing. It is matched by capability and input
  digest. Two identical calls in one activity are matched in order.
- **A miss fails the call** as `not_recorded`, naming the input digest.
  Replay never falls back to a live call, so a changed prompt shows up as a
  failure and not as a silent bill.
- **The effect log says so.** A replay substitute has its own implementation
  label, so every replayed call is marked in the record, and in the
  activity's metrics as `replayed`.
- **The clock is not replayed.** It runs for real in an eval.

### 4. Where the recordings come from: a choice for the owner

Every live call already lands in the effect log, already redacted. So
whatever the eval replays, the effect log is where it was first recorded. The
open choice is where an eval reads recorded responses from.

| Option | How it works | For | Against |
|---|---|---|---|
| **A. Files beside the eval, exported from the effect log** | `centurion eval --live` runs the cases, then exports each case's `process.exec` calls from the effect log to files committed beside the eval. Replay reads the files. | CI replays with no database and no login. A changed recording shows in the pull request's diff. | Two copies of the same call: the log and the file. Prompts and outputs land in the repository. |
| **B. The effect log of an earlier run** | An eval names a baseline run, or an archived benchmark run. Replay reads that run's effect log directly. | One source of truth. Nothing is committed. Archived runs become replay sources for free. | CI needs the database or an archive of it. A recording can't be reviewed in a pull request. Retention and capture `metadata` can remove what replay needs. |

**Recommended: A.** Evals live beside the code, and their recorded responses
should too, reviewed in the same pull request. B stays available later for
re-running archived runs as benchmarks, which read their own effect log. The
earlier draft's recordings, keyed by the model request, are dropped under
either option: a recording is a capability call now.

### 5. Tests

Pull request #21's fixture vendor, a stand-in `claude` and `codex` with
scripted behaviours, tests `process.exec` itself and the activities' parsers
in CI, with no login. A manual `make live-smoke` runs one real call per CLI to
catch flag drift when a CLI updates.

## Alternatives rejected

- **The supervisor inside a native model-call activity** (the earlier draft).
  The owner moved the backends into Lua, and process execution into a
  capability that any activity can use.
- **Replay at the model-call level,** keyed by the model request. It would
  skip the Lua that builds arguments and parses output, so the code most
  likely to break when a CLI changes would never be evaluated.
- **The CLIs in their full agent mode,** with tools and a workspace. That is a
  whole-task vendor agent, which direction.md rules out of Centurion; it
  belongs to impulsor.
- **Replay that falls back to live on a miss.** A prompt change would cost
  money with no signal.

## Consequences

- `process.exec` is the one native piece the Claude and Codex slice needs,
  and the sandboxed exec tool (ADR-0040) can grow from it later.
- An eval exercises the whole activity, Lua included, against recorded
  output, for free.
- Changing a prompt or a model invalidates its recordings, by design.
  Re-recording is `centurion eval --live`.
- The CLI backends are temporary. Their lossy edges are recorded per call in
  `extras.ignored`, and the Anthropic API adapter replaces them over an HTTP
  capability.

## References

- [direction.md](../direction.md): Capabilities and grants, Lua activities
  and retries, The effect log, Secrets and retention, Evals, Backends.
- [Assessment of pull request #21](../assessments/2026-12-05-pr-21-process-supervision.md).
- [ADR-0059](0059-model-calls-as-lua-activities-and-content-blocks.md),
  [ADR-0061](0061-lua-evals-beside-the-code.md), ADR-0040 (contained
  execution).
- centurion-engine: ADR-0030, ADR-0031 and ADR-0032
  ([proposed](https://github.com/locumipsum/centurion-engine/pull/93)).
