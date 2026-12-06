# 0059 — The model-call activity, its content-block format, and per-call metrics

- Status: proposed
- Date: 2026-12-06
- Author: Claude Code agent, scoping the slice after engine ADR-0014 phase 3
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

[direction.md](../direction.md) fixes the shape of a model call: one activity
is exactly one model call, the loop that decides what to call next is Lua,
and traces are stored in Centurion's own content-block format, never a
vendor's. It leaves the contract itself to design: "Still to design before
steps 2 and 3: the tool-call activity's interface and the content-block
message format in detail" ([substrate-roadmap.md](../substrate-roadmap.md)).

The owner set the next slice on 2026-12-05: individual Claude and Codex
calls, an example workflow, metrics for those calls, and an eval framework
([ADR-0061](0061-lua-evals-beside-the-code.md)). Every piece of that slice
reads this contract: the backends produce it
([ADR-0060](0060-headless-claude-and-codex-backends-and-replay.md)), loops
consume it, evals score it, and metrics are read from it.

## Decision

### 1. One contract, `model.call@1`

A single activity contract serves every backend. The backend is an input, so
switching from Claude to Codex, or from a live call to a recorded one,
changes one field and not the loop.

- **Effect class: `idempotent`.** A model call changes nothing outside
  Centurion, so repeating it after an ambiguous attempt is safe. It costs
  money or plan time again; run budgets (engine ADR-0012) cap that.
- **Registered through the engine's extension registry**, like every
  Centurion activity, so the engine's history is the call ledger.

### 2. Input

```json
{
  "backend": "claude_code",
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

- `backend` (required): `claude_code`, `codex` or `replay` in this slice;
  `anthropic` and others later.
- `model` (required): passed to the backend as is.
- `system`, `messages` (required): the conversation in content blocks.
- `response_schema` (optional): a JSON Schema the reply must match. Both
  headless CLIs accept one (`--json-schema`, `--output-schema`), and it is
  how a loop gets structured output before tools exist.
- `max_output_tokens`, `sampling` (optional): best effort. A backend that
  can't honour a setting records that in the output's `extras.ignored`,
  instead of failing.
- `extras` (optional): provider-specific fields, opaque to Centurion.
- **Tools are not in `model.call@1`.** The tool-call interface is roadmap
  step 3; it adds `tools` and the `tool_use` and `tool_result` blocks in a
  new contract version.

### 3. Content blocks, version 1

A message is `{"role": "user" | "assistant", "content": [block, …]}`. A
block is an object with a `type`:

| Type | Fields | Where |
|---|---|---|
| `text` | `text` | input and output |
| `json` | `value` | output, when `response_schema` was given: the parsed reply |

Anything a provider returns that isn't one of these, such as a thinking
block or a cache hint, goes in the call's `extras`, keyed by provider. A
format revision by a vendor changes an adapter, never a stored trace.

### 4. Output, and the metrics on every call

```json
{
  "content": [{"type": "json", "value": {"summary": "…"}}],
  "stop_reason": "end_turn",
  "usage": {"input_tokens": 812, "output_tokens": 95, "cache_read_tokens": 0, "cache_write_tokens": 0},
  "cost_usd": 0.0041,
  "latency_ms": 5210,
  "backend": "claude_code",
  "model": "claude-sonnet-4-6",
  "backend_version": "2.1.337",
  "replayed": false,
  "extras": {}
}
```

- `stop_reason`: `end_turn`, `max_tokens`, `refusal` or `other`.
- **Metrics are part of the result**, so every call's numbers are in the
  engine's history and survive with the run:
  - `usage`: tokens by kind. A backend that doesn't report one leaves it
    `null`; it is never estimated.
  - `cost_usd`: what the backend reports. On a subscription backend it is
    the CLI's notional figure, and `extras.billing` says so. `null` when
    unknown.
  - `latency_ms`: measured by Centurion, from process start to parsed reply.
  - `backend_version`: the CLI or API version, so a number can be traced to
    what produced it.
  - `replayed`: true when the result came from a recording
    ([ADR-0060](0060-headless-claude-and-codex-backends-and-replay.md)). A
    replayed call reports the recorded numbers, and reports are labelled
    with how many calls were replayed.
- **Reading them.** `centurion run metrics <run>` sums the `model.call`
  results over a run tree: calls, tokens by kind, cost, latency (total,
  p50, p95), by backend and model. `--json` gives the same for export. A
  dashboard is the team's own tool, fed from that JSON; Centurion doesn't
  build one (direction, "Metrics and context views").
- **Failures** use the engine's failures-as-values (ADR-0020):
  - `backend_unavailable`: the CLI is missing, logged out or unauthorized;
    not retryable.
  - `rate_limited`: retryable, with the backend's retry-after when it gives
    one.
  - `invalid_output`: the reply didn't parse or didn't match
    `response_schema`; retryable once.
  - `not_recorded`: replay found no recording; not retryable.

### 5. The Lua side

Each backend gets a thin Lua module that builds the input and schedules
`model.call@1`: `claude.lua` (`claude.call{…}`), `codex.lua`
(`codex.call{…}`), and `model.lua` (`model.call{backend = …}`) for code that
takes the backend as a parameter. These modules are what
[ADR-0061](0061-lua-evals-beside-the-code.md)'s `_eval.lua` files sit beside,
and they need Lua modules in the engine (engine [ADR-0029](https://github.com/locumipsum/centurion-engine/pull/92), proposed).

## Alternatives rejected

- **One contract per backend** (`claude.call@1`, `codex.call@1`). Swapping
  the model, which is the point of the evals, would change the activity, and
  metrics would need a union over contracts.
- **Store the vendor's own message format.** A vendor revision would break
  old traces, against direction.md's invariant.
- **Metrics in a separate table.** The result is already durable, versioned
  and tied to the run. A second record could disagree with it.

## Consequences

- Loops, evals and metrics all read one shape, and the same loop runs
  against another backend or model by changing one input.
- Until roadmap step 3, a loop can't hand tools to a model. Structured
  output (`response_schema`) carries the slice's example loop.
- `cost_usd` on a subscription backend is notional. Reports show the
  billing kind next to it, so it isn't read as money spent.

## References

- [direction.md](../direction.md): Model-call activity, Backends, Evals,
  Metrics and context views, Invariants.
- [ADR-0060](0060-headless-claude-and-codex-backends-and-replay.md),
  [ADR-0061](0061-lua-evals-beside-the-code.md).
- centurion-engine: ADR-0012 (run budgets), ADR-0020 (failures as values),
  [ADR-0029](https://github.com/locumipsum/centurion-engine/pull/92) (Lua modules, proposed).
