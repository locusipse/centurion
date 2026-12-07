# 0059 — Model calls as Lua activities, the content-block format, and per-call metrics

- Status: proposed
- Date: 2026-12-06
- Author: Claude Code agent, scoping the slice after engine ADR-0014 phase 3
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

[direction.md](../direction.md) fixes what a model call is and where it
runs:

- **A model call is one capability call,** recorded on its own in the effect
  log. An activity may prepare context and make more than one model call. The
  loop's decisions stay in the workflow (Decisions, "Model-call granularity",
  decided 2026-12-05 and 2026-12-06).
- **Native code is only capabilities.** An activity may be Lua over them, and
  every Centurion capability is implemented in Centurion (Decisions,
  "Effects", "Capabilities in the engine").
- **The first backends are Lua activities over process execution.** Building
  the command arguments, parsing the output and extracting usage and cost are
  Lua (Decisions, "First backends", decided 2026-12-06).
- **Traces use Centurion's own content-block format,** never a vendor's
  (Invariants).

The owner set the slice on 2026-12-05: individual Claude and Codex calls, an
example workflow, metrics for those calls, and an eval framework
([ADR-0061](0061-lua-evals-beside-the-code.md)).

An earlier draft of this ADR, in the same pull request, made the model call
one native activity, `model.call@1`, with a `backend` input, an `idempotent`
effect class, and thin Lua modules wrapping it. The owner's design of
2026-12-05 and 2026-12-06 replaces that. Two parts of it survive: the
content-block format (§3) and the metrics on each result (§4).

## Decision

### 1. Claude and Codex calls are Lua activities

- **Two activities, `claude_call` and `codex_call`,** each one file in
  Centurion's Lua library folder: `claude_call.lua` and `codex_call.lua`,
  with their evals beside them ([ADR-0061](0061-lua-evals-beside-the-code.md);
  [Where files live](../architecture.md#where-files-live)).
- **Each makes one model call per invocation:** one run of the vendor's CLI
  through the `process.exec` capability
  ([ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md)).
  Its Lua builds the arguments, passes the prompt on stdin, parses the
  output into content blocks, and extracts usage and cost.
- **The backend is the activity a workflow calls.** Both take the same
  request (§2) and return the same result (§4), so a loop that takes the
  activity name and the model as inputs runs against another backend or
  model by changing those inputs. No native `model.call` contract and no
  `backend` field exist.
- **Other activities may make more than one model call,** for example
  context preparation followed by the call. These two make exactly one, so
  their evals measure one call.

### 2. The request

```json
{
  "model": "claude-sonnet-4-6",
  "system": "You summarise diffs in one paragraph.",
  "messages": [
    {"role": "user", "content": [{"type": "text", "text": "…"}]}
  ],
  "response_schema": {"type": "object", "properties": {"summary": {"type": "string"}}},
  "max_output_tokens": 2048,
  "sampling": {"temperature": 0.2},
  "extras": {}
}
```

- `model`, `system` and `messages` are required. `response_schema`,
  `max_output_tokens`, `sampling` and `extras` are optional.
- A setting the CLI can't honour is recorded in the result's
  `extras.ignored`, rather than failing the call.
- Tools are not in this request. The tool-call interface is roadmap step 3,
  and adds `tools`, `tool_use` and `tool_result` in a later version.

**The command lines the Lua builds,** checked on 2026-12-06 against Claude
Code 2.1.337 and codex-cli 0.174.0:

```
claude -p --output-format json --model <model>
       --system-prompt <system> --tools "" --strict-mcp-config
       --setting-sources "" --no-session-persistence --disable-slash-commands
       [--json-schema <schema>]

codex exec --json --ephemeral --ignore-user-config --ignore-rules
           --skip-git-repo-check -s read-only -m <model>
           [--output-schema <file>] -
```

- **Claude Code:** `-p` takes one prompt, so earlier messages are rendered
  into stdin as a labelled transcript. That is lossy, and the API adapter
  removes it. To verify while building: whether `--bare` strips the remaining
  base prompt without requiring an API key, and whether `--system-prompt`
  replaces it entirely in this version.
- **Codex:** to verify while building: how to set the system prompt (there is
  no flag; a `-c` instructions key, or a prefix in the prompt), and whether
  `-s read-only` in an empty directory keeps it to one turn without tool use.
  `--output-schema` takes a file, which the activity can't write itself; the
  `process.exec` input carries it as a named input file
  ([ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md) §1).

### 3. Content blocks, version 1 (unchanged from the earlier draft)

A message is `{"role": "user" | "assistant", "content": [block, …]}`. A
block is an object with a `type`:

| Type | Fields | Where |
|---|---|---|
| `text` | `text` | request and result |
| `json` | `value` | result, when `response_schema` was given: the parsed reply |

Anything a provider returns that isn't one of these, such as a thinking
block or a cache hint, goes in the result's `extras`, keyed by provider. A
vendor's format revision changes a Lua parser, never a stored trace.

### 4. The result, and the metrics on every model call

```json
{
  "content": [{"type": "json", "value": {"summary": "…"}}],
  "stop_reason": "end_turn",
  "model_calls": [{
    "usage": {"input_tokens": 812, "output_tokens": 95, "cache_read_tokens": 0, "cache_write_tokens": 0},
    "cost_usd": 0.0041,
    "billing": "subscription",
    "latency_ms": 5210,
    "backend": "claude_call",
    "model": "claude-sonnet-4-6",
    "backend_version": "2.1.337",
    "replayed": false,
    "effect": {"attempt": 1, "position": 0}
  }],
  "extras": {}
}
```

- `stop_reason`: `end_turn`, `max_tokens`, `refusal` or `other`.
- **One `model_calls` entry per model call the activity made,** so an
  activity that makes several reports each. `claude_call` and `codex_call`
  report one.
- **The metrics, per call:**
  - `usage`: tokens by kind, from the CLI's output. A kind the CLI doesn't
    report is `null`, never estimated.
  - `cost_usd`: what the CLI reports. On a subscription it is the CLI's
    notional figure, and `billing` says so. Codex reports none: `null`.
  - `latency_ms`: from the `process.exec` call's own record in the effect
    log, not from clock readings in Lua. A retried activity whose call was
    memoized reports the original call's latency (spec,
    [Lua activities and retries](../spec.md#lua-activities-and-retries)).
  - `backend_version`: the CLI's version, so a number can be traced to what
    produced it.
  - `replayed`: true when a replay substitute answered the call
    ([ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md)
    §3).
  - `effect`: the call's place in the effect log, so the full input and raw
    output can be opened from the result.
- **Reading them.** `centurion run metrics <run>` sums `model_calls` over a
  run tree: calls, tokens by kind, cost, and latency (total, p50 and p95), by
  backend and model. Calls that were memoized on a retry count once, and a
  replayed call is labelled. `--json` gives the same for export to the team's
  own dashboards (direction, "Metrics and context views").

### 5. Retries: the owner's rule, not an effect class

The earlier draft's "`idempotent`; a repeat costs again" is replaced by the
retry rule (spec,
[Lua activities and retries](../spec.md#lua-activities-and-retries)):

- **The activity is the retry unit,** with its policy (attempts and backoff)
  set where the workflow calls it.
- **The model call is marked fine to run again.** `process.exec` defaults to
  once, because it could run any command, so these activities pass
  `again = true` on their call. An unfinished call runs again on a retry.
- **A retry doesn't pay twice.** A finished call with the same input returns
  its recorded output, so a failure after the call, such as a parse error in
  the Lua, retries without a second model call.
- **Failures, as values:**
  - `backend_unavailable`: the CLI is missing, logged out or unauthorized.
    Not retryable.
  - `rate_limited`: retryable, with the CLI's retry-after when it gives one.
  - `invalid_output`: the reply didn't parse or didn't match
    `response_schema`. These two activities report it as not retryable,
    because a retry would get the same memoized reply back, and let the
    workflow decide whether to call again, which is a new model call. That is
    how these activities are written, not a platform rule (direction,
    "Which failures to retry is the author's choice"). Another author may
    handle a bad reply differently, for example by asking once more inside
    the activity with the error included, which is a new input.
  - `not_recorded`: a replay substitute had no recording. Not retryable.

## Alternatives rejected

- **One native contract, `model.call@1`, with a `backend` input** (the
  earlier draft of this ADR). It puts argument building and output parsing in
  C++, which the owner moved into Lua so that a new provider adapter is a file
  and not a rebuild.
- **One activity per call, with no context preparation inside it.** The owner
  decided that an activity may prepare context and make more than one model
  call. Each call is still recorded on its own, in the effect log.
- **Store the vendor's own message format.** A vendor revision would break
  old traces, against direction.md's invariant.
- **Metrics in a separate table.** The activity's result is durable,
  versioned and tied to the run, and the effect log has the raw output and
  timing. A third record could disagree with both.

## Consequences

- A loop, an eval and the metrics read one shape for every backend, and a new
  backend is one Lua file.
- The parsers are Lua, and they run in evals against recorded output
  ([ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md) §3),
  so a parser change is evaluated like any other change.
- Until roadmap step 3, a loop can't hand tools to a model. Structured output
  (`response_schema`) carries the slice's example loop.
- `cost_usd` on a subscription is notional, and reports show `billing` beside
  it.
- Everything here needs the engine's capabilities, Lua activities and effect
  log (engine ADR-0030 to ADR-0032,
  [accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)).

## References

- [direction.md](../direction.md), as it stood when this ADR was written; its
  content is now in [spec.md](../spec.md) (Effects, Model-call activity,
  Backends, Lua activities and retries, The effect log, Metrics and context
  views, Invariants) and [ADR-0063](0063-effects-reach-the-world-through-granted-capabilities.md).
- [ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md),
  [ADR-0061](0061-lua-evals-beside-the-code.md).
- centurion-engine: ADR-0020 (retry policy, failures as values); ADR-0030,
  ADR-0031 and ADR-0032
  ([accepted 2026-12-06](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)).
