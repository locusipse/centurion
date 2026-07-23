# 0037 — In-process catalog-revision notifier for WatchModels live follow

- Status: accepted
- Date: 2026-07-22

## Context

The daemon-private bounded replay-to-live adapter
(`src/cmd/daemon/service/bounded_stream.cppm`) is the single mechanism behind
the `WatchRun`, `WatchConsole`, and `WatchModels` server streams fixed by
[ADR-0032](0032-canonical-rpc-semantics-artifact-streams-and-authenticated-grpc-transports.md)
(§ Bounded replay-to-live streams). `WatchRun` (task 5328) and `WatchConsole`
(task 5327) were migrated onto it; `WatchModels` was the last leg and could not
follow without new notification topology. This ADR records that topology.

The adapter is strictly **hint-driven**: for a live follow it subscribes to a
post-commit hint source, captures the durable high-water, drains replay pages
through it, then waits on hints. It has no internal poll mode. `WatchModels`, by
contrast, was still a hand-rolled loop that slept 100 ms between forward reads
of `model_registry_repository::catalog_revisions_after` with **no subscription**
(the pre-migration `console_engine::watch_models`). Two substrate gaps blocked a
straight migration (recorded in plan-895 decision 792):

- **No in-process hint source for the catalog.** The store exposes a
  per-connection `catalog_revision_hook` / `notify_catalog_revision`
  (`store.cppm`), but SQLite commit hooks are per-connection and the only writer
  of catalog revisions is the model-refresh worker's repository connection. A
  `WatchModels` follower opens its own short-lived read connection and therefore
  cannot observe the writer's commits through any per-connection hook — it
  cannot self-wire. A follow migrated without a hint source would silently
  degrade live model-follow to "drain the backlog, then idle to the stream
  horizon," delivering later revisions only when some unrelated event happened
  to wake the connection.
- **No high-water read.** `catalog_revisions_after` only reads strictly forward
  from a cursor, so the adapter's `high_water_source` — which must report the
  current durable high-water *at subscribe time* — had nothing to call.

Per CLAUDE.md and [the ADR conventions](README.md), new cross-cutting
notification topology touching the coroutine/executor/store concurrency surface
requires a recorded decision. An exploratory `model_catalog_subscription`
prototype (a standalone condition-variable feed with its own hand-rolled
replay-to-live loop) had been sketched but was never consumed by any production
path; it is retired by this decision in favor of reusing the hardened shared
primitives.

## Decision

Add an **in-process catalog-revision notifier** as a new key on the console
engine's existing coalescing hint substrate
(`notify::sequence_notifier`, `src/lib/notify/notify.cppm`) — the same substrate,
`publish_key` / `subscribe_key` / `wait_key_for` surface, that already carries
the per-session `WatchConsole` keys. The catalog uses one **global** key
(`model-catalog:revisions`), because the catalog has a single durable revision
sequence shared by every provider and follower.

- **Publisher (one, through the composition root).** The model-refresh worker's
  repository is the catalog's single writer. Its post-commit
  `catalog_revision_hook`, wired in the composition root (`engine.cpp`), calls
  the new `console_engine::publish_catalog_revision(sequence)`, which publishes
  the hint on the global key. This mirrors exactly how the run and console
  notifiers are wired from `engine.cpp` (the store event hooks call
  `run_notifier::publish` / the console notifier). The hook is guarded so a
  revision committed by startup seed-reconciliation before the console engine
  exists drops its hint harmlessly.
- **Subscriber.** `console_engine::watch_models` drives the bounded adapter with
  a `subscribe_source` that subscribes to the global key before the first
  durable read, a `high_water_source` backed by the new
  `model_registry_repository::latest_catalog_revision_sequence()`
  (`SELECT COALESCE(MAX(sequence), 0)`, no schema change), and a `replay_source`
  backed by `catalog_revisions_after`. `WatchModels` follows purely on hints,
  with no durable poller: the catalog has a single writer (the refresh worker's
  repository), whose post-commit hook publishes on every commit once the console
  engine exists, so no live commit advances the durable sequence without a hint.
  The only hint-less commits are the startup seed-reconciliation revisions, which
  precede any follower and are observed through the subscribe-time high-water read
  and replay, not a hint. The subscribe-before-high-water ordering closes the
  capture gap: the subscription is registered before the high-water is read and
  the store commits durably before it notifies, so a revision landing in that
  window raises the follower's high-water through the live subscription rather
  than being stranded. (`WatchConsole` retains a poller because console entries
  have append paths that commit without publishing a hint; the catalog has exactly
  one hinted writer, so `WatchModels` needs none.)

The hint hand-off carries no authority: a hint is a lossy, best-effort wake, and
the follower always re-reads the durable catalog. This is the same lossy-hint
contract the run/console notifiers already document.

## Congruence with the replay filter

The hint space and the replay filter are **congruent**: both range over the one
global catalog-revision sequence. `catalog_revisions_after` reads that sequence
forward, and a hint fires only when a revision on that sequence commits.
`bounded_stream.cppm` names this exact caller — "Model catalog watch: global
notify key, global catalog revision replay" — as one of the two congruent
pairings its empty-page tolerance is designed around. So an empty replay page is
structurally impossible for this caller, and the adapter's
consumer-cancel-overrides-`producer_complete_` fix (task 5373, the P0 that
ADR-0036's context records) carries forward unchanged: `WatchModels` consumes
the shared adapter and introduces no new loss or reorder path. `WatchModels`'
`terminal_source` is always false and its `completion_source` returns true only
for a replay-only caller — the deliberate open-ended live case — so a live
follow idles on hints, never to the deadline, and never self-completes.

## Alternatives considered

- **Ship the `model_catalog_subscription` prototype** (a bespoke
  condition-variable feed with its own replay-to-live loop). Rejected: it is a
  second, parallel catalog-follow implementation that duplicates — and would
  have to independently re-earn — the no-loss/no-duplication guarantees the
  shared bounded adapter already carries (ADR-0032, ADR-0036, task 5373). Two
  substrates for one job is exactly the kind of dead parallel path that hides
  ordering defects. It was never consumed by production and is retired.
- **A dedicated, separate notifier object for the catalog.** Rejected: the
  console engine already owns a `notify::sequence_notifier`, and `WatchModels`
  is a `ConsoleService` RPC hosted by that same engine. Reusing the existing
  key-namespaced substrate for one additional global key is smaller, and shares
  the substrate's tested quiesce/exception-containment behavior, rather than
  standing up and separately hardening a second notifier.
- **A store-level global commit hook independent of connections.** Rejected: it
  is a larger store-concurrency change than the problem needs. The catalog has a
  single writer, so publishing from that writer's existing post-commit hook —
  routed through the composition root exactly like the other notifiers — is
  sufficient and stays within the established wiring pattern.

## Consequences

- `WatchModels` follows live model-catalog revisions through the same bounded
  replay-to-live adapter as the other two watches, with immediate hint-driven
  delivery, replacing the 100 ms poll. The three watch legs now share one
  streaming mechanism.
- The console engine's single `notify::sequence_notifier` now carries both the
  per-session console keys and the one global catalog key. The catalog's sole
  publisher is the refresh worker's repository hook, routed through the
  composition root.
- **Client-contract delta (congruent with the ADR-0035 family).** The
  pre-migration poll loop read forward from any cursor and silently returned an
  empty replay for a resume cursor past the durable tail; the shared adapter
  validates the resume cursor against the durable high-water and reports
  `invalid_argument` for one that is ahead of it, matching the other two
  migrated watches. And, as for `WatchRun`/`WatchConsole`, a slow `WatchModels`
  consumer can now terminate with a resumable `resource_exhausted` carrying a
  last-safe `after_revision` cursor. Neither is a new wire contract — both are
  the ADR-0032 stream contract now reachable on this RPC — but an old client must
  handle them.
- A follow occupies one bounded blocking-pool worker, one transiently-joined
  producer thread, and one SQLite connection (the producer's) for its lifetime,
  exactly as ADR-0036 bounds the other two watches; this ADR adds no new
  thread-growth or connection-growth vector.
