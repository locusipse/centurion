# 0035 — WatchRun/WatchConsole post-migration client-contract deltas

- Status: proposed
- Date: 2026-07-22

## Context

ADR-0032 "Bounded replay-to-live streams" establishes the daemon-private
bounded adapter that Run, console, model, and artifact server streams share.
WatchConsole (task 5327) and WatchRun (task 5328) were migrated off their
hand-rolled synchronous replay-then-follow loops onto that adapter. Each
migration preserved the durable cursor, the resume-cursor-on-saturation
behavior, and old-client semantics, but each also carries a small
client-observable behavior change relative to the pre-migration loop. Both
changes were recorded only in the migration commit messages, so an integrator
reading the wire contract cannot learn them without reading git history.

This ADR records the two deltas. Per CLAUDE.md, ADR-0032 is accepted and
therefore immutable; following the precedent set by ADR-0034 (which extended
ADR-0032's bounded-stream section with the non-resumable oversized-item
carve-out rather than editing the accepted text), this ADR extends ADR-0032
rather than amending it. It settles no new design decision — it documents
already-shipped behavior that both migrations accepted — so it is filed for
the record and does not change any code.

## Decision

This decision extends ADR-0032. The bounded-stream contract in ADR-0032, as
narrowed by ADR-0034, applies without change. This ADR records two
client-observable deltas the two watch migrations introduced.

### 1. WatchRun's notifier path suppresses a mid-stream `not_found`

WatchRun's notifier path maps its terminal shortcut into the adapter's
`completion_source`: a bounded single-row run read per producer wake
(`run_service.cpp`, the `completion_source` lambda). When that read fails or
returns no row, the callback returns `false` — "indeterminate; re-ask after the
next hint" — rather than surfacing an error. The pre-migration wait callback
could instead surface a mid-stream `not_found` from the equivalent read, so a
transient or absent completion read no longer terminates the stream.

This suppression is deliberate and benign under the surface's own invariants:

- Run existence is gated at stream start — WatchRun rejects an unknown run
  before it begins following, so a run that is followable was proven to exist.
- Run rows are not deleted mid-follow, so a mid-stream empty read does not
  correspond to a real deletion.
- A persistent read fault does not hang the stream silently: the durable
  `replay_source` path surfaces it as `source_failure`, which does terminate the
  stream. Only the transient completion-probe `not_found` the old callback could
  have surfaced is now suppressed.

Applies to: the WatchRun notifier path. The retained poll path is byte-for-byte
unchanged. WatchConsole's `completion_source` reports the caller's follow intent
and reads no durable state, so it has no analogous read to fail.

### 2. A bounded-queue `resource_exhausted` termination mode is new to both streams

Both migrations place each subscriber behind the adapter's item and
serialized-byte queue ceilings, which the pre-migration synchronous loops
lacked:

- WatchRun: 256 queued items and an 8 MiB queued-serialized-byte ceiling
  (`run_service.cpp`). The byte ceiling sits well above the 1 MiB per-response
  wire bound so a single valid run event never trips the non-resumable
  `item_too_large` gate.
- WatchConsole: 256 queued items and a byte ceiling of four times the per-entry
  hydration capacity (`console_engine.cpp`), sized so a single hydrated console
  entry never trips `item_too_large`.

A slow client can therefore now be terminated with canonical
`resource_exhausted` and a typed last-safe durable cursor on either stream. This
outcome is not a new contract: it is exactly the resumable, gap-free-cursor
overflow ADR-0032 already defines (with ADR-0034's oversized-item carve-out
mapping to `internal`). What is new is its reachability on the Run and Console
watch surfaces. An old client of these two RPCs that never previously observed
`resource_exhausted` from them must now handle it by reconnecting from the
reported last-safe cursor, per the ADR-0032 reconnect guarantee.

Applies to: WatchRun and WatchConsole.

## Alternatives considered

- **Edit ADR-0032's bounded-stream section directly.** Rejected: ADR-0032 is
  accepted and immutable per CLAUDE.md. The same reasoning that produced
  ADR-0034 as an extension rather than an edit applies here.

- **Record the deltas only in the migration commit messages and the
  `bounded_stream.cppm` Doxygen.** Rejected: both are client-observable
  wire-contract facts, and an integrator must learn them from the contract
  without reading git history. ADR-0034 already set the precedent that a
  client-visible stream-contract fact belongs at the ADR layer.

- **Add a separate client-contract document under `docs/`.** Rejected: the repo
  has no such document. The wire-contract facts for these streams live in
  ADR-0032 and ADR-0034, so an adjacent extension ADR is the lighter,
  convention-fitting home; a new top-level doc would fragment the one source of
  truth.

## Consequences

- An integrator reading ADR-0032, ADR-0034, and this ADR has the full
  client contract for the Run and Console watch streams: resumable
  `resource_exhausted` with a last-safe cursor, non-resumable `item_too_large`
  mapped to `internal`, and these two migration deltas.
- WatchRun clients must not rely on a mid-follow `not_found` to detect a
  vanished run: run existence is a start-of-stream gate, runs are not deleted
  mid-follow, and a persistent read fault surfaces as `source_failure`.
- WatchRun and WatchConsole clients must handle `resource_exhausted` with a
  typed last-safe cursor by reconnecting from that cursor — a path old clients
  of these RPCs may not previously have exercised.
- This ADR is `proposed`: it records already-shipped, accepted behavior for
  review. On acceptance its index status line flips to `accepted`.
