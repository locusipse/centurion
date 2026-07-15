# 0013 — Authority-preserving console context snapshots

- Status: accepted
- Date: 2026-07-14

## Context

An `interactive.chat.turn` agent activity must receive bounded conversation
history and remain replayable after restart. Console entries are the
authoritative transcript, while prompt and activity records are lower-authority
execution metadata. Copying transcript content into those records would create
two durable authorities and make later authorization, retention, and integrity
rules ambiguous.

Replay also cannot silently recompile from whatever history happens to be
visible later. It must prove which committed entries were selected, which
compiler and budgets selected them, and that the authoritative entry bytes have
not changed or disappeared.

## Decision

Persist one immutable `agent_context_snapshots` row per `agent.run` activity and
one ordered `agent_context_snapshot_entries` lineage row per selected console
entry. The snapshot records the authorized console session, turn, workflow run,
activity, model profile, compiler and tokenizer versions, frozen entry/byte/token
limits, aggregate usage, truncation decision, and a canonical SHA-256 snapshot
hash. Lineage rows record only entry identity, session sequence, kind, and the
SHA-256 of the authoritative `console_entries.content_json` bytes.

The compiler reads only committed `user_input` and `assistant_output` entries in
the authorized turn's console, never entries after the turn's input. It selects
a contiguous newest suffix under all frozen limits, always including the current
input, then renders the selection in increasing session sequence. Limits count
the exact canonical rendered JSON bytes; the versioned deterministic token
estimate is `ceil(bytes / 4)`.

Replay rehydrates content from `console_entries`, verifies every identity,
sequence, kind, and content hash, reconstructs the canonical rendering, and
verifies the snapshot hash. A missing or changed source, authorization mismatch,
activity/run mismatch, or compiler/profile/budget mismatch fails closed. Context
content is returned to the live `agent.run` preparation seam but is never copied
into the snapshot tables.

## Alternatives considered

- **Store the rendered transcript in prompt metadata.** Rejected because it
  duplicates data authority and complicates retention and authorization.
- **Recompile from current console history on every retry.** Rejected because a
  retry could observe a different suffix or compiler policy.
- **Select arbitrary entries that individually fit.** Rejected because skipping
  an oversized recent entry while retaining older history is surprising and
  weakens deterministic conversational ordering.
- **Mark the full agent/model stack ready with the compiler.** Rejected because
  agent sessions, model routing, and the model/tool loop are separate durable
  prerequisites and remain fail-closed until independently implemented.

## Consequences

Context replay depends on retained authoritative console entries and fails
closed on integrity drift. Snapshot metadata is compact and safe to inspect but
cannot render a transcript without an authorized data-authority read. Compiler
or tokenizer changes require a new version and do not reinterpret existing
snapshots. The migration is reversible, with downgrade intentionally discarding
only derived context lineage.
