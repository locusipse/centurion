# 0049 — On-demand shared host: exclusive startup, ownership lifetime, and stale-endpoint recovery

- Status: accepted
- Date: 2026-09-09

## Context

[ADR-0042](0042-consumer-boundary-for-library-consumption.md) fixes that
Centurion supplies generic runtime, extension, and protocol-client contracts and
that consumer bootstrap policy is the consumer's own work.
`docs/library-consumption.md`'s "On-demand lifecycle" section is the generic half
Centurion still owes: *"One startup owner holds an OS-backed lock per canonical
profile/state identity. Waiters join readiness with a bounded deadline and verify
protocol, configuration, and extension compatibility."*

Nothing implements it today. `centurion::client::resolve_endpoint` resolves a
configured endpoint and connects; if nothing is listening the call simply fails.
Every consumer that wants a host started on demand would therefore write its own
racing-start, liveness, and recovery logic, and each copy would face the same
three problems:

1. **Two callers, two hosts.** Two processes that find no listener both start
   one. Both bind the same canonical socket path
   (`~/.centurion/runtime/centuriond-v1.sock`, constructed identically by
   `config::load_service_plane_snapshot` and `config::load_client_settings`).
   `unix_listener::prepare_socket_path` already refuses to replace a socket that
   answers a probe connect, and `unlink_socket_after_failed_bind` already
   refuses to delete a live winner's socket — but decision 835 records the
   remaining window between that probe and `BuildAndStart` as an accepted gap,
   and nothing at all prevents two runtimes from opening the same database and
   racing for it. Both callers reach that window because nothing serialized them
   before it.
2. **A stale endpoint is indistinguishable from a live one.** A host that
   crashed leaves its socket file and its recorded endpoint behind. A caller
   that treats "file exists" as "host is live" hangs; a caller that treats
   "connect failed" as "host is dead" and reclaims the endpoint will eventually
   do so to a host that was merely slow.
3. **A pid is not a liveness proof.** The obvious repair for (2) — record the
   host's pid and probe it — is the trap. Pids are recycled. A recovery that
   removes an endpoint because "pid 4242 is not our host any more" is right;
   one that *keeps* an endpoint because "pid 4242 exists" is wrong, and one that
   kills or displaces a host because a recycled pid looked wrong is worse.

Problem (3) is not new here. [ADR-0046](0046-effect-evidence-admission-and-outcome-identity.md)
and its predecessor already settled it for activity process attestation:
`extension::attest_process_start` reads the kernel's own start marker
(`/proc/<pid>/stat` field 22 with the boot identifier on Linux,
`proc_pidinfo`'s BSD task info on macOS), `extension::classify_process_ownership`
reports `reused` on a bare pid match, and a host that cannot obtain a trustworthy
marker **records that inability** instead of substituting a placeholder — because
two substituted placeholders compare equal and manufacture a false `owned`.

## Decision

Add **`centurion::host`** (`src/lib/host/`), a public library that coordinates
on-demand startup for one canonical host identity. It owns four things and
nothing else: the identity, the exclusive-startup lock, the published endpoint
record, and the join/recover decision. It does not own retirement (task 6475) or
drain and shutdown (task 6476); it defines the state vocabulary those build on.

### The lock is the authority on liveness; the pid is never the authority

`host::startup_lock` holds an advisory whole-file exclusive lock (`flock`
`LOCK_EX | LOCK_NB`) on `~/.centurion/runtime/host-<digest>.lock` for the entire
lifetime of the host process. The kernel releases it when that process exits, by
any means, including `SIGKILL` and a kernel panic's reboot. There is no cleanup
path to get wrong and no timeout to tune.

Two consequences follow, and they are the whole design:

- **Exclusive startup is decided by the kernel.** Under a genuine race every
  contending caller calls `flock` on the same inode. Exactly one returns 0; every
  other returns `EWOULDBLOCK`. There is no window in which two callers both
  believe they may start, because the check and the acquisition are the same
  syscall. A caller that loses does not retry the lock; it becomes a waiter.
- **Reclamation of an endpoint requires holding that lock.** A live host holds
  it, so a live host's endpoint is structurally unreclaimable. This is what makes
  the pid safe to consult at all: pid evidence can only ever *veto* a
  reclamation, never authorize one.

A third consequence is inherited rather than designed: because the lock is
acquired before the launcher runs, decision 835's accepted TOCTOU window between
`unix_listener::prepare_socket_path`'s liveness probe and `BuildAndStart` is no
longer reachable by two callers that both bootstrap through `centurion::host`.
The window is not closed — a process that constructs a `daemon::runtime`
directly still reaches it — so this narrows the exposure rather than retiring the
decision.

### The endpoint record, and what it carries about the process

The owner publishes `~/.centurion/runtime/host-<digest>.json` only **after** its
launcher reports readiness. The record carries the canonical identity, the socket
path, an `instance_id_` minted per host instance, the catalog digest observed at
readiness, and the owner's process claim as
`extension::attest_process_start` produced it.

A host that cannot attest itself publishes a record with **no typed process
identity** and `"attested": false`, exactly as
`evidence_publisher::publish_process_start` does. `classify_process_ownership`
then receives `nullopt` for the recorded claim and answers `unknown`. That is
structural rather than conventional: `host_endpoint_record::process_identity_` is
an `optional`, there is no placeholder to write into it, and
`encode_endpoint_record` emits the flag from the option's engagement rather than
from a separate boolean a caller could disagree with.

Publication is atomic against a concurrent reader: the record is written to a
sibling temporary in the same owner-only directory and `rename`d into place, so a
reader observes the previous record or the new one, never a half-written one.

### Stale-endpoint recovery is a pure decision over three facts

`host::classify_stale_endpoint` is a pure function of
`stale_endpoint_evidence{lock_acquired_, ownership_, endpoint_present_}`,
in the same spirit as `extension::reconcile`: it holds no file handle, performs
no I/O, and is exercised across its whole truth table with no processes at all.

| `lock_acquired_` | `ownership_` | result |
|---|---|---|
| `false` | *any* | `live_owner` |
| `true` | `owned` | `indeterminate` |
| `true` | `reused` / `foreign` / `unknown` | `reclaimable` |

The first row is the one scenario 2669 is about. **PID evidence cannot promote a
row above the lock.** A recycled pid that happens to attest as `owned` against a
record written by a long-dead host still yields `live_owner` while any process
holds the lock, and the classifier is never even consulted in that case.

The second row is the deliberate fail-closed case: we hold the lock, yet the
recorded process is *provably* the one that published the record. Those two facts
contradict each other (a live owner would still hold its lock), so something is
wrong that we cannot name — a replaced lock file, a copied state directory, a
filesystem where `flock` does not do what it claims. We refuse to reclaim and
report a bounded diagnostic rather than displacing a process that is measurably
alive.

The third row is the honest reading of a pid that proves nothing. `reused` and
`foreign` say the recorded process is gone; `unknown` says we cannot tell. All
three are reclaimable **because the lock already established that the owner is
gone**, not because of what the pid said. This is why `unknown` does not deadlock
recovery: a host that could never attest itself is recoverable exactly like one
that could.

### Bounded readiness is a waiter's contract, not an owner's

A waiter polls for a published, compatible record until a caller-supplied
deadline and then fails `readiness_timeout`. It never acquires the lock and never
touches the record.

The owner is deliberately **not** bounded by that deadline. The deadline is
passed *into* the launcher so it can bound itself, but the bootstrap does not
abandon a launcher that overruns. Abandoning a half-initialized owner is
precisely how a second host gets started: the lock would have to be released
while a runtime that already opened the database, and may already be listening,
is still coming up. An owner that overruns and then succeeds publishes its record
and is used; an owner that fails releases the lock, having published nothing, and
the next caller becomes the owner. "Another caller can recover" is therefore a
property of publishing last, not of a timeout.

### Compatibility is verified before the caller ever submits

`host::verify_compatibility` compares record schema version, protocol version,
state digest, profile fingerprint, and — when the caller declares one — catalog
digest, returning the first mismatch as a typed `incompatibility` whose detail is
bounded to a fixed byte length and carries only truncated digests, never caller
content. A mismatch is a refusal to join, never a reclamation: reclamation needs
the lock, which the incompatible live host is holding. So an incompatible host is
reported, not displaced, and no request is attached to it.

Note which of those five checks can actually fire through `acquire_host`, because
it is not obvious and it is the reason the catalog is deliberately *not* part of
the identity. Protocol version, state digest, and profile fingerprint are inputs
to `identity_digest`, so two callers that disagree on any of them resolve to
different lock and record paths and never contend at all — the identity
*partitions* the coordination namespace rather than being re-checked inside it.
Those three checks therefore fire only against a record that was tampered with,
hand-published, or produced by a digest collision, and they are retained as
defense in depth rather than as the primary mechanism. The catalog digest is
excluded from the identity precisely because it changes while a host runs, which
makes catalog disagreement the one compatibility refusal reachable on the normal
path. Schema version is unreachable through `acquire_host` for a third reason:
`decode_endpoint_record` fails closed on an unknown schema, so such a record
never becomes a candidate.

Against an established connection the guarantee is stronger than the record
check. A Unix socket connection is bound to an inode; a replacement host that
unlinks and rebinds the path creates a *new* inode, and existing connections stay
with the old one and fail. A connection therefore cannot be silently redirected
to a different instance — it can only break. `host::verify_session_current`
re-reads the record and compares `instance_id_` so a caller that reconnects
learns it reached a different instance instead of assuming it did not.

### This coordination state is a file, not a row

No migration accompanies this ADR. Host coordination state is process-lifetime
state: its correct behavior after a crash is to *not survive*, which is the
opposite of what the durable store guarantees. A `hosts` table would have to be
swept, and the sweep would need exactly the liveness authority the lock already
is. The database is also the resource whose exclusive use the lock protects, so
resolving ownership through it would be circular.

### Where an admission-path refusal must go, when one is added

This ADR adds no refusal to `start_run` or `start_bundle_run`, so
[ADR-0048](0048-bundle-admission-lifecycle.md)'s positional rule is not exercised
here. It binds tasks 6475 and 6476 regardless, and restating it is the point: a
refusal that reads mutable host state — a `draining` flag, an idle-retirement
decision, a readiness state — is safe only if it sits **after**
`bundle_repository::replay_start`, or is supplied through `create_run`'s
`deterministic_failure` parameter, which is consulted after the replay inside the
same `BEGIN IMMEDIATE`. `host::lifecycle_state` exists so those tasks have a
vocabulary to refuse in; it deliberately gates nothing in `run_service` today.

## Alternatives considered

- **A pid file plus `kill(pid, 0)`.** Rejected: this is exactly the recycled-pid
  false positive, and it is the failure scenario 2669 names. It also cannot
  distinguish "host exited cleanly" from "host was killed", which the lock does
  for free.
- **A lock whose staleness is decided by a timestamp or heartbeat.** Rejected:
  it replaces a kernel guarantee with a tunable, and every value is wrong for
  some host — too short displaces a slow starter, too long strands recovery.
- **`O_EXCL` lock-file creation.** Rejected: the file outlives the process, so it
  reintroduces the stale-lock problem the kernel-held lock does not have.
- **A `hosts` table with a startup transaction.** Rejected above: durability is
  the wrong property, and the database is the protected resource.
- **Binding the socket as the exclusive claim** (bind fails if in use).
  Rejected: on the Unix domain a stale socket file makes `bind` fail with
  `EADDRINUSE` whether or not anything is listening, so it reports the opposite
  of liveness in exactly the case that matters; and unlinking before binding —
  the standard repair — is precisely the "displace a live owner" bug.
- **Bounding the owner's readiness with the waiter's deadline.** Rejected above:
  abandoning a launcher means releasing the lock while a runtime is coming up.
- **A second attestation scheme for hosts.** Rejected: `centurion::extension`'s
  is already public, already handles the unattestable case structurally, and
  already has the property this decision needs. A second one would be a second
  place for the placeholder-token mistake to be made.

## Consequences

`centurion::host` links `centurion::extension` (and transitively
`centurion::store`, which owns `effect_process_identity`), so it is a host-side
library and is not reachable from `centurion::client` — the
`CLIENT_LIBRARY_DIRECTORY` rule keeps that direction structural, and the
dependency runs host → client, never the reverse.

The winning caller *becomes* the host in its own process, because the lock must
be held by the process that owns the runtime. A bootstrap that instead spawned a
detached child would have to transfer lock ownership to that child before
publishing the record; that topology is not supported, and the launcher callback
therefore runs in the owner process.

Task 6475 inherits `lifecycle_state` and the record's `ready_at_ms_` as the base
for an idle policy; task 6476 inherits the ownership handle whose release is the
only thing that ends a host's claim on the identity, and must retract the
published record before releasing it so no waiter joins a draining host.
