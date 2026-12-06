# 0060 — Headless Claude Code and Codex backends, and recorded replay

- Status: proposed
- Date: 2026-12-06
- Author: Claude Code agent, scoping the slice after engine ADR-0014 phase 3
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

[direction.md](../direction.md#backends) picks headless Claude Code and
headless Codex as the first live backends, each stripped down to a single
model call, so loops can be built on a subscription before the API adapter
exists. It also wants a replay backend that returns recorded results at no
cost. [ADR-0059](0059-model-call-activity-and-content-blocks.md) defines the
`model.call@1` contract they all serve.

The direction lists the limits of the stripped-down CLI: its tool calls are
lossy, a small system prompt remains, it has no sampling controls, its
billing can surprise, and its flags must be checked against `--help`.
Pull request #21 left reusable pieces, per its
[assessment](../assessments/2026-12-05-pr-21-process-supervision.md): a
process supervisor, Claude Code and Codex output parsers, credential
redaction, a version probe and a fixture vendor. It also left a shape to
avoid: running a whole vendor agent in a workspace.

The flags below were checked on 2026-12-06 against Claude Code 2.1.337 and
codex-cli 0.174.0.

## Decision

### 1. Every live backend runs the CLI the same contained way

- **Through Centurion's process supervisor**, re-landed from pull request
  #21 as `centurion.exec`. It puts the CLI in its own process group, enforces
  a deadline (SIGTERM, then SIGKILL until the group is gone), bounds and
  encodes output, gives a closed environment, and resets signals before
  `exec`.
- **In a fresh empty directory** per attempt, removed afterwards, with its
  own HOME and TMPDIR. The CLI sees no repository, no settings, no skills,
  no MCP servers and no hooks.
- **An environment allowlist.** The child gets PATH, the locale, and the
  backend's login, nothing else. `ANTHROPIC_API_KEY` and `OPENAI_API_KEY` are
  stripped unless the backend's configuration opts into API billing, so a
  subscription call can't quietly bill at API rates.
- **The prompt goes on stdin**, never in argv, so it doesn't show in `ps`.
- **The version is probed once per process** (`--version`) and recorded on
  every result as `backend_version`.
- **Output is parsed into ADR-0059's result**, keeping the content blocks
  and the stop reason, which pull request #21's parsers dropped. Its
  recorded captures become parser test inputs once re-recorded with these
  flags.

### 2. `claude_code`

```
claude -p --output-format json --model <model>
       --system-prompt <system> --tools "" --strict-mcp-config
       --setting-sources "" --no-session-persistence --disable-slash-commands
       [--json-schema <schema>]
```

- One turn. Earlier messages are rendered into the stdin prompt as a
  labelled transcript, because `-p` takes one prompt. That is lossy, and the
  API adapter removes it.
- Usage, `total_cost_usd` and the result come from the JSON output; the cost
  is marked notional on a subscription.
- **To verify while building:** whether `--bare` strips the remaining base
  prompt without requiring an API key, and whether `--system-prompt`
  replaces it entirely in this version.

### 3. `codex`

```
codex exec --json --ephemeral --ignore-user-config --ignore-rules
           --skip-git-repo-check -s read-only -C <empty dir> -m <model>
           [--output-schema <file>] -
```

- The JSONL event stream gives the final message and the token counts.
  Codex reports no cost, so `cost_usd` is `null`.
- **To verify while building:** how to set the system prompt (no flag; a
  `-c` instructions key or a prefix in the prompt), and whether `-s
  read-only` in an empty directory is enough to keep it to one turn without
  tool use.

### 4. `replay`, and where recordings live

- **A recording is one call's result, keyed by its request.** The key is a
  SHA-256 of the canonical JSON of the request's deciding fields: the
  backend, model, system, messages, `response_schema`, `max_output_tokens`
  and sampling. A recorded call's result is stored with its usage, cost,
  latency and backend version, and its raw output as `extras`.
- **Recordings are files beside the code that made them**, in Go's
  `testdata` idiom: `testdata/<name>_eval/recordings/<key>.json`. They are
  committed, so CI replays them without a login and at no cost.
- **`replay` never falls back to a live call.** A missing key fails the call
  as `not_recorded`, naming the key, so a changed prompt shows up as a
  failure instead of a silent bill.
- **Recording is a mode of the live backends**, switched on by the eval
  runner's `--live` ([ADR-0061](0061-lua-evals-beside-the-code.md)), or by a
  recordings directory in the run's options. A live call in that mode
  writes its recording after it parses.
- A replayed result has `replayed: true` and the recorded numbers.

### 5. Tests use the fixture vendor, not the real CLIs

Pull request #21's fixture vendor, a stand-in `claude` and `codex` with
scripted behaviours, is reshaped to one call. CI never needs a login. A
manual `make live-smoke` runs one real call per backend to catch flag drift
when a CLI updates.

## Alternatives rejected

- **The CLIs in their full agent mode,** with tools and a workspace. That is
  a whole-task vendor agent, which direction.md rules out of Centurion
  (impulsor's job).
- **Recordings in the database.** They have to be shared, reviewed in pull
  requests and replayed in CI with no prior run, so they live in the
  repository.
- **Replay that falls back to live on a miss.** A prompt change would cost
  money with no signal.

## Consequences

- A loop runs on a Max subscription, and its evals run free in CI against
  recordings.
- Changing a prompt or a model invalidates its recordings, by design.
  Re-recording is `centurion eval --live`.
- The CLI backends are temporary. Their lossy edges (multi-turn rendering,
  no sampling) are recorded per call in `extras.ignored`, and the Anthropic
  API adapter (roadmap step 6) replaces them.

## References

- [direction.md](../direction.md): Backends, Decisions (vendor agents),
  Gaps (secrets).
- [Assessment of pull request #21](../assessments/2026-12-05-pr-21-process-supervision.md):
  the supervisor, parsers, redaction, version probe and fixture vendor.
- [ADR-0059](0059-model-call-activity-and-content-blocks.md),
  [ADR-0061](0061-lua-evals-beside-the-code.md).
