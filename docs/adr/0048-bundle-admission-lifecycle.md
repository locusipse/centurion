# 0048 — Bundle admission lifecycle: publication, rollback, withdrawal, and uninstall

- Status: accepted
- Date: 2026-09-09

## Context

[ADR-0047](0047-host-installed-bundle-admission.md) made a workflow bundle the
immutable, host-installed admission contract for one workflow: `workflow_bundles`
rows can never be updated or deleted, `(bundle_name, bundle_version)` resolves to
exactly one row, and `bundle_run_admissions` rows are immutable, undeleted, and
are the read-authorization target for the run they admitted. That immutability is
the point — an edited bundle would silently change what an installed name means —
and ADR-0047 explicitly rejected adding a `retired_at` column as speculative,
recording that "retirement is separate mutable state and belongs in its own table
with its own decision." This is that decision.

What immutability leaves unsolved is everything an operator does *after*
installation. A host today can install `acme.reindex@2` beside `@1`, and both
remain equally startable forever. There is no way to say:

- **which version a new start should get.** A caller must name `name@version`, so
  "upgrade" means changing every caller, and nothing durable records the host's
  intent. Two callers on different deployment lags silently run two versions.
- **that a version should stop admitting new runs.** Nothing withdraws a bundle.
  A workflow found to be defective keeps admitting starts as long as its name and
  version are known, and the only way to stop it would be deleting a row the
  schema refuses to delete for good reasons.
- **that a workflow is no longer offered at all.** There is no uninstall. The
  closest available action — dropping rows — is exactly what would destroy the
  admission evidence that gives a non-console run its owner.

`docs/library-consumption.md` records this as the open choice "Choose bundle
retirement and grant semantics. Bundle rows are immutable, so softening either
requires separate mutable state and its own decision."

The constraint that shapes the answer is that none of these operations may
rewrite history. A run admitted under a version pinned that version's definition
and input contract at admission time; withdrawing the version later must not
change what that run means, what it replays, or who may read it.

## Decision

Add **`workflow_bundle_lifecycle`** (migration 0028): one mutable row per
installed bundle version, carrying the only two facts a host decides after
installation. It sits *alongside* the immutable rows and never touches them.

### Three admission states, one per installed version

- **`installed`** — startable by `name@version`, but not the name's selection.
- **`published`** — additionally the single version a start that names no version
  resolves to.
- **`retired`** — admits no new run under any selector, and is retained forever.

Installation writes the lifecycle row in the same transaction as the bundle row,
in state `installed`. **Installation is not publication**: deploying a binary
that happens to install one more version must not silently reroute an existing
name to it. Publication is always an explicit act, and migration 0028's backfill
publishes nothing for the same reason — inventing a selection (the greatest
installed version, say) would make an upgrade's behavior depend on whether a host
installed before or after the migration.

### Publication is atomic because the schema makes it atomic

A partial unique index — `unique (bundle_name) where admission_state =
'published'` — makes "at most one published version per name" structural.
`publish` demotes the current selection and promotes the new one in one
transaction, demote strictly first because SQLite checks a unique index per
statement. A reader therefore observes the old selection or the new one, never
two and never none.

The alternative was to keep the selection in application code: read the current
publication, then write two rows. Rejected for the reason every other invariant
on these tables is structural — a second call site, or a concurrent host, would
be able to produce two published versions, and `published()` would then resolve
one name to two different implementations with no way to say which is right.

**Rollback is publication of an older version**, not a reversal. Selecting
`@1` again after publishing `@2` is a new decision recorded the same way, and it
touches neither installed row, neither definition, nor any admission or run.
"Roll back without rewriting history" is not a promise the code keeps; it is a
property of a design where the only writable thing is the selection.

### Retirement is terminal, and withdrawal is not deletion

A retired version can never admit again. A trigger refuses any transition out of
`retired`, and a second trigger refuses deletion of a lifecycle row.

Terminality was the harder call. Reversible retirement would make "roll forward
after an accidental withdrawal" a one-liner. Rejected: the reason a version was
withdrawn is not recorded, so un-retiring is a decision made without the
information that motivated the original one, and the fail-closed reading is the
only one that cannot be produced by a mistake. Rolling forward means publishing a
version that was never withdrawn — which is the same explicit act as any other
publication. This also makes migration 0028's downgrade guard meaningful: a
downgrade that dropped the table would return every withdrawn version to service.

Retirement is emphatically **not** a retention sweep. Nothing is deleted: not the
bundle row, not its definition, not `bundle_run_admissions`, not the run, not its
events. That is what makes ADR-0047's immutable admission row do the work here —
a run admitted before withdrawal keeps its owner, its frozen source, and its
frozen contract, and stays readable through `GetRun`/`WatchRun`/`follow_run`
exactly as before.

### Withdrawal is fenced at the schema, and answered honestly at the service

A trigger on `bundle_run_admissions` refuses any insert whose bundle does not
have a lifecycle row in `installed` or `published`. It fails closed on a *missing*
lifecycle row too: a bundle whose lifecycle is unknown admits nothing rather than
everything. That fence is structural precisely so a second call site cannot
weaken it (ADR-0047's own words about migration 0027).

Note the exact bound on that claim. What 0028 makes structural is that an
*admission* names a bundle whose lifecycle is `installed` or `published`. "Every
installed bundle has a lifecycle row" is **transactional, not structural**:
`bundle_repository::install` writes the bundle and its lifecycle row in one
transaction, but nothing in the schema requires a `workflow_bundles` insert to
be accompanied by one. A raw insert bypassing the repository therefore produces
a bundle that `authorized_bundles` hides, `admission_state` reports empty for,
and `start_bundle_run` answers `internal` on. That fails closed, which is why it
is a bound on the claim rather than a hole in it.

`run_service::start_bundle_run` refuses earlier, so a caller gets an answer rather
than an opaque constraint failure — and it gives the **byte-identical `not_found`**
an unknown bundle gives. Whether a host once offered a workflow is not something a
refusal may disclose, for the same reason ADR-0047 refuses to distinguish an
unknown bundle from an unauthorized one. It commits a durable `failed` ledger row,
so a retry of a *refused* identity replays that refusal rather than re-deciding it.

The safety of every refusal on this path — this one included — is **positional,
not a property of what the predicate reads**. `start_bundle_run` replays a
completed identity — through `bundle_repository::replay_start`, a read that
applies exactly the fence `admit_ledger` applies — **ahead of every predicate
that decides a new refusal**. Anything placed after that replay is safe because
a completed identity can never reach it, whatever it reads; anything placed
before it is reachable by a caller whose start already succeeded, whatever it
computes. Withdrawal was the refusal that first made this visible: without
care, a caller whose start succeeded, and who then lost its acknowledgement and
retried across a retirement, would be answered `conflict` and could never
recover its run identifier. "Every run it admitted stays readable" does not
help a caller that does not know the run id.

It is tempting to describe the safe refusals instead as "pure functions of the
request and the frozen bundle row" — an empty name, an ambiguous selection, a
reserved key, a contract mismatch — and the withdrawal check as the odd one out
because it reads mutable lifecycle state. That framing is wrong in both
directions and must not be used to justify where a refusal is placed.

It is **over-restrictive**: every one of those checks is safe purely because it
sits after the replay, not because of what it reads. A predicate that read
mutable state could sit there just as safely, and one already does —
`start_bundle_run`'s incomplete-configuration check reads `_policy_snapshot`
versus `_budget_snapshot` state *before* the replay, which is only benign
because it commits nothing and is recoverable, unlike a withdrawal refusal that
would be permanent.

It is **wrong in the dangerous direction**: *which* frozen bundle row a "pure"
predicate is even evaluated against is itself mutable, because bundle selection
happens through `use_published_version` before any of "pure" checks run.
`check_bundle_input` — offered above as the paradigm case of purity — is a
function of the request and *whichever* row `published()` or `find()` resolved,
and that resolution changes across a `publish` (rollback included) despite the
request being byte-identical. A predicate that is "pure" in the sense of having
no side effects can still answer differently for the same request depending on
host state read moments earlier in the same call. Placed before the replay,
such a refusal would strand a committed start exactly as an unguarded
withdrawal check would.

The two selectors also do not read the lifecycle uniformly, which is why
correctness cannot be reasoned about read-site by read-site. A bundle row
installed without its lifecycle row (a host defect: §"Note the exact bound on
that claim" above) answers differently depending on how it was selected: a
named `find(name, version)` returns the bundle row regardless of lifecycle, so
the subsequent `admission_state` lookup finds nothing and `start_bundle_run`
answers `internal`; `published(name)` inner-joins
`workflow_bundle_lifecycle` in its own query, so the same lifecycle-less bundle
is invisible to it and `start_bundle_run` answers `not_found` instead — the
same withdrawn-bundle answer, for an unrelated reason. Both answers are
individually correct (a lifecycle-less bundle admits nothing under either
selector), but neither is a fact about "purity"; both are exactly the fence
each query applies for its own reasons.

Withdrawal narrows which starts a host admits; it never reopens one it already
admitted. Retirement stays terminal, because nothing here un-retires anything: a
*new* identity is still refused.

A replayed response projects its bundle from the run's own
`bundle_run_admissions` row rather than from the request's fresh resolution.
`StartBundleRunResponse` exists to correlate a run with the bundle that admitted
it, and `use_published_version` resolves to a different row after a rollback, so
reusing the request's resolution would report the version published *now* beside
a run an older or newer one admitted — two halves of one message naming
different bundles.

A bundle with **no** lifecycle row is different: that is a host defect, reported
as `internal` and committing nothing, exactly as ADR-0047 treats a malformed
host-installed contract, so repairing it is not shackled to a durable refusal the
host caused.

### Uninstall is a set-based drain

`uninstall(name)` retires every version of a name in one transaction, so there is
no window in which one version of an uninstalled workflow is still startable.
"Drain" is admission-level: the host stops admitting new runs while in-flight
runs continue to completion under the versions that admitted them. Uninstalling a
name with no installed versions retires nothing and succeeds — an empty catalog
is a valid catalog, not a degraded one.

### The catalog is what the host still offers

`authorized_bundles` excludes retired versions, in the query rather than as a
post-filter, for the same reason authorization is in the query: a withdrawn
bundle is never read into memory and cannot leak through a later change to how
the page is projected. `ListWorkflowBundles` therefore lists nothing for an
uninstalled workflow while every run it admitted stays readable.

### Lifecycle operations are host-process capabilities

`publish`, `retire`, and `uninstall` are `bundle_repository` methods reached only
from the host process. No RPC installs a bundle (ADR-0047) and none publishes,
withdraws, or uninstalls one. A `RetireBundle` RPC would let a transport
credential deny service for every other principal a bundle authorizes, which is
the mirror image of the grant `RegisterBundle` would have handed out.

### The wire says which version is selected, and lets a start ask for it

Two appended fields, no renumbering and no field changing meaning:

- `WorkflowBundle.published` (8) — whether this listed version is the selection.
  Mutable lifecycle state joined onto the frozen row, not part of it.
- `StartBundleRunRequest.use_published_version` (6) — select whatever the host
  published instead of naming a version. Setting it with a non-zero
  `bundle_version` is refused: a start states one selection, and silently
  preferring either would let a caller believe it pinned a version it did not.

The tempting alternative was to give `bundle_version = 0` the meaning "published",
since the service already refuses that value. Rejected: it changes what an
existing field means within a versioned package, which is precisely why ADR-0047
declined to reuse `StartRun` with a bundle field. An explicit boolean costs one
field number and reads as what it is.

The canonical request digest appends its published-selection marker **only when
the flag is set**, so a request written before the selector existed keeps the
digest it already committed under and a retry across an upgrade replays instead of
surfacing as an idempotency conflict. The two selections remain distinguishable
because a published selection requires an unset `bundle_version` and a named one
requires a non-zero version.

### The capability probe covers both halves

`bundle_schema_ready` now probes the lifecycle slice as well as the bundle tables.
Admission consults the lifecycle on every start, so a database migrated to 0027
but not 0028 would otherwise advertise `centurion.workflow.bundles` and then fail
every start with an opaque store error. Both halves of what the surface needs, or
neither.

## Alternatives considered

- **A `retired_at` column on `workflow_bundles`.** Rejected by ADR-0047 already,
  and correctly: the row is immutable, and adding a mutable column to it would
  either break that immutability or require dropping the update trigger that
  makes redefinition impossible.
- **Derive the selection as the greatest non-retired version.** Rejected: it
  makes installing a version for testing publish it, and it makes rollback mean
  retiring the newer version — conflating "not selected right now" with "withdrawn
  forever," which the terminality rule then makes irreversible.
- **Keep publication in application code.** Rejected above: two published rows
  become reachable, and the ambiguity has no correct resolution.
- **Reversible retirement.** Rejected above: the withdrawal reason is not
  recorded, so the fail-closed reading is the only safe one, and rolling forward
  already has an explicit expression.
- **A `RetireBundle` or `PublishBundle` RPC.** Rejected: a transport credential
  would gain the ability to deny service to every other authorized principal.
- **`bundle_version = 0` as the published sentinel.** Rejected above: it changes
  an existing field's meaning inside a versioned package.
- **Delete rows on uninstall.** Rejected: it destroys the admission evidence that
  gives a non-console run its owner, which is the single thing ADR-0047 added to
  close the "any principal may read any non-console run" hole.
- **Guard the 0028 downgrade on publication as well as retirement.** Rejected:
  publication only selects a version for a start that names none, and no such
  start exists before 0028, so losing a selection withdraws nothing that was
  previously reachable. Only retirement *narrows* what may be started, so only
  retirement blocks the downgrade.

## Consequences

An embedding host now expresses a full lifecycle without any row ever being
rewritten: install a version, publish it when it should take new starts, publish
an older one to roll back, retire one to stop it, uninstall a name to stop all of
them. Every one of those is a write to a single mutable table whose worst failure
mode — a lost selection — is structurally impossible to make ambiguous.

The cost is that publication is a second step. A host that installs a bundle and
expects it to be startable by name must publish it; installing alone leaves it
reachable only by `name@version`. That is deliberate, and it is the same
strictness ADR-0047 chose when it made widening a bundle's authorization set
require a version bump.

Retirement being terminal means an accidental withdrawal cannot be undone; the
recovery is to install a new version. For a bundle whose whole frozen tuple is
unchanged, that means bumping `bundle_version`, since redefinition under an
installed version is refused. This is a real operational cost and it is accepted
in exchange for a withdrawal that cannot be silently reversed.

Migration 0028's downgrade aborts while any version is retired. A database that
withdrew nothing downgrades, reapplies, and keeps every identity it had — the same
posture migration 0026's downgrade takes toward recorded admissions.

The `centurion.workflow.bundles` capability now requires the lifecycle slice, so a
deployment migrated to 0027 reports the surface as unsupported rather than
advertising it and refusing every call. That is a narrowing of what the existing
capability key claims, and it is the honest one.
