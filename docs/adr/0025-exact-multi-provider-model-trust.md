# 0025 — Exact multi-provider model trust and catalog states

- Status: accepted
- Date: 2026-07-17

## Context

ADR-0017 established SQLite-backed model capability trust, exact discovery
intersection, atomic qualified generations, and fail-closed readiness for the
initial OpenAI route. Expanding interactive routing across reviewed OpenAI,
Anthropic, and Antigravity variations must preserve those boundaries while
making support, modality, provider-adapter behavior, catalog visibility, and
route priority explicit.

Discovery can prove only that an exact provider/model pair was reported in a
bounded catalog. It cannot prove that Centurion can encode requests, normalize
streams, enforce tool and structured-output semantics, or safely interpret a
provider-reported response identity. Family resemblance, mutable aliases, and
provider-wide assumptions would allow inventory evidence to select trusted
behavior. Conversely, hiding discovered-but-untrusted or reviewed-but-
unavailable identities would prevent operators from distinguishing missing
readiness from missing trust.

## Decision

This decision extends ADR-0017 without superseding or weakening it. Centurion
trusts only a compiled, reviewed manifest entry for one case-sensitive exact
`(provider, model)` identity. The manifest uses no wildcard, prefix, provider-
wide, family-name, display-label, or discovery-derived trust. It explicitly
classifies every reviewed variation by lifecycle, interactive-chat support,
and modality, including unsupported image-only identities. A trusted
unsupported entry is classification and visibility, not execution authority;
an unknown discovered identity remains inventory evidence only.

Each trusted entry names an allowlisted compiled adapter profile. The initial
profiles are `openai-chat-completions-v1`,
`anthropic-via-openai-chat-completions-v1`, and
`antigravity-via-openai-chat-completions-v1`. Profiles may share encoding and
stream-normalization implementation, but each profile owns its exact request
features, finish and tool semantics, response-identity rules, and credential-
free compatibility fixtures. Manifest data cannot provide executable adapter
code. An identity is executable only when its active reviewed entry is chat-
supported, has text-chat modality, names a compiled adapter, passes the
adapter's required compatibility fixtures, and exactly matches current
successful discovery evidence.

Provider-reported response identity must equal the requested identity, except
for an explicitly enumerated immutable provider snapshot form proven safe by
that adapter's compatibility fixtures. Mutable aliases, family aliases,
discovery-derived aliases, and unreviewed reported forms fail closed. An
accepted snapshot form is response evidence only; it does not replace or
rewrite the exact identity frozen in route provenance.

The daemon projects the union of reviewed registry state and latest discovery
evidence as five row states:

- `qualified`: active, trusted, chat-supported, adapter-compatible, and present
  in the active successful discovery generation;
- `unavailable`: active, trusted, and chat-supported, but absent from current
  readiness or cleared by a failed refresh;
- `inventory_only`: discovered without a reviewed trust entry;
- `unsupported`: reviewed as non-chat or incompatible; and
- `retired`: retained only as historical provenance.

Global readiness remains separate from row state and distinguishes no
successful refresh, failed or stale refresh, an empty catalog, no qualified
routes, invalid seed state, unsupported adapter state, and an executable
generation. A failed refresh preserves the previous successful snapshot for
audit but clears new-admission readiness exactly as ADR-0017 requires. The
catalog exposes every bounded exact variation and its stable reviewed reason;
visibility never grants routing authority.

Manifest bytes produce a deterministic digest and registry generation. A
reviewed metadata change adds immutable registry entries and retires superseded
active entries without rewriting historical provenance. Durable identity is
the exact `(provider, model)` pair: a pin follows the newest active reviewed
entry for that same pair across metadata generations, while retirement without
an active exact replacement blocks it. It never follows a family, alias, or
similar name.

Stable numeric registry priority defines `Auto` order. The initial order is
exactly `openai/gpt-5.4-mini`, then `openai/gpt-5.4`, followed by other
qualified reviewed routes in explicit priority order with provider and model
as exact deterministic tie-breakers. Health or cooldown filtering may remove
candidates only from the frozen qualified set; it cannot create trust or
reorder identities through inference.

This ADR must be accepted before dependent registry schema, wire, or runtime
changes merge.

## Alternatives considered

- **Trust all discovered identities or provider capability extensions.**
  Rejected because discovery is availability evidence and must not authorize
  Centurion adapter behavior.
- **Infer support from provider, family, prefix, display label, or mutable
  alias.** Rejected because related names are distinct identities and inference
  would fail open as providers add or retarget models.
- **Accept any provider-reported dated or family-like identity.** Rejected
  because syntax alone does not establish immutability or equivalence; only
  exact identity or explicitly enumerated fixture-proven immutable snapshots
  are safe.
- **Hide unknown, unsupported, unavailable, or retired variations.** Rejected
  because operators need complete bounded inventory and provenance without
  conflating visibility with execution authority.
- **Continue admission from the last successful discovery after refresh
  failure.** Rejected by ADR-0017's readiness contract: retained inventory is
  audit evidence, not current authorization.
- **Let discovery order, provider preference, or model-family aliases choose
  `Auto`.** Rejected because route order must be reviewed, deterministic, and
  stable across refresh and restart.

## Consequences

Centurion can show a complete multi-provider catalog while ensuring only exact,
reviewed, fixture-compatible identities become executable. Adding a provider,
model variation, snapshot response form, or adapter capability requires an
explicit manifest and fixture review; newly discovered identities remain
non-executable until then.

Registry reconciliation, qualification, catalog projection, pin resolution,
and `Auto` ordering now have deterministic identity and provenance contracts.
This increases manifest and compatibility-fixture maintenance and may
deliberately leave a visible model unavailable or unsupported when provider
behavior is ambiguous. Availability is traded for fail-closed trust, and the
dependent schema and runtime work remains separate.
