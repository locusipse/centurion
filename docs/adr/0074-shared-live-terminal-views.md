# 0074 — Shared live terminal views

- Status: accepted
- Date: 2026-12-07
- Author: Codex, workspace work item 28
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: Owner instruction to merge and continue after review of [Centurion pull request #49](https://github.com/locusipse/centurion/pull/49)

## Context

The TUI and Explorer share workflow history under [ADR-0070](0070-one-run-event-stream-with-two-clients.md).
Operators also need to find and watch the actual virtual terminal for a running
activity. An active screen belongs to one attempt, and a retry can have a
different screen and recording.
[Product request](https://github.com/locusipse/products/blob/main/company/inbox/2026-12-07-shared-live-terminal-view.md) ·
[Explorer playback](https://github.com/locusipse/products/blob/main/centurion-explorer/specs/spec.md) ·
[Impulsor snapshot and event API](https://github.com/locusipse/impulsor/blob/main/src/session/session.cppm)

## Decision

- Centurion owns a local, read-only live-session service. An active entry binds
  an opaque session identifier to its run, activity, and attempt. The host
  publishes the entry only for a terminal it owns. It removes the active entry
  at exit, cancellation, or loss of its worker. A retry registers a new entry.
- Both clients use the same discovery and snapshot operations. Discovery can
  be narrowed to a run or attempt. The local service checks the authenticated
  caller's access to the owning run before listing an entry or opening it.
  Access is checked again on every read. If authorization cannot be confirmed,
  the service returns no session data.
- A session's explicit live-screen policy applies before any frame leaves
  Centurion. The first implementation withholds content unless the active
  profile allows it for that caller. Its frame contains only a bounded
  rendered snapshot, native dimensions, and an increasing revision. No raw
  PTY stream or terminal response channel is exposed. Existing recording and
  retention policies continue to govern playback independently.
  [ADR-0065](0065-secrets-stay-out-of-lua-and-off-disk.md) ·
  [ADR-0073](0073-bounded-impulsor-session-calls.md)
- The first client implementation fetches the current snapshot on attach
  and polls while the view is open. A revision check avoids retransmitting
  identical frames. It can recover from a missed update by fetching the
  latest frame. The host retains only current state in memory. The run-event
  history remains separate.
- Both viewers expose a terminal list and an entry point from the owning
  attempt. They preserve the guest's native dimensions, with scrolling or
  clipping in smaller panes. Closing a viewer does not change the session.
  On exit, the viewers show the attempt's status and link to a finalized
  recording where available.

## Alternatives considered

- Use the recorded cast as the live source. Casts can be disabled or
  metadata-only, and playback verifies finalized evidence.
- Add a separate connection to Impulsor from each client. This would move the
  workflow authorization and attempt lookup into the viewers.
- Add snapshot events to durable workflow history. Screens can change often,
  are only needed while watching, and may contain transient data.

## Consequences

Build and verify the local registry, access checks, and snapshot lifecycle
first. Then wire the TUI and Explorer and exercise both against the same
synthetic run. Acceptance covers two concurrent terminals, unauthorized
discovery and direct access, output withholding, reconnect, detach, and
exit-to-replay. No vendor authentication is needed for this coverage.
