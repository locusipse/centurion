# 0047 — Host-installed bundle admission for non-console starts

- Status: accepted
- Date: 2026-09-08

## Context

[ADR-0042](0042-consumer-boundary-for-library-consumption.md) fixes the consumer
boundary: Centurion provides generic runtime, extension, and protocol-client
contracts, and a client uses the service protocol without obtaining execution
state access. `library-consumption.md` records the remaining gap as
"Consumer-selected workflow admission — versioned definitions exist;
`WorkflowService` exposes get/list, not registration. Generic non-console
admission remains a Centurion capability to design."

What exists today is narrower than it looks. `RunService.StartRun` is already
non-console and already ledger-backed, but it names an opaque
`workflow_definition_id` and requires only a non-empty principal. Three
consequences follow, and none of them is a capability a consuming product can
build on:

- **Nothing installs a workflow.** A definition reaches the database only
  through the console-authoring path, so an embedding host has no way to say
  "this workflow is available to start". `WorkflowService` has no server
  implementation at all — both of its RPCs are wire-frozen protos with no
  `rpc_operation`, no semantics row, and no dispatcher — and both of its
  requests take a `console_session_id`, which is exactly the console coupling a
  non-console admission must avoid.
- **Any authenticated principal may start any definition.** `start_run` applies
  no per-definition authorization, so a definition a model proposed inside one
  operator's console (origin `generated`) can be started by any other
  authenticated principal that learns its identifier.
- **Any authenticated principal may read the resulting run.**
  `authorize_run_lineage` refuses a run *claimed by a console* the principal
  does not own, and deliberately leaves a run no console claims on "the ungated
  baseline run surface". A non-console run is claimed by no console, so it has
  no owner at all.

There is also no validation of what a caller may send: `StartRun` accepts any
`Struct` and stores it verbatim as the run's durable input, which a workflow
later reads. Nothing distinguishes a field the host supplied from one the caller
invented.

The durable machinery this needs already exists and is not in question.
[ADR-0005](0005-durable-authenticated-request-ledger.md) fixes the request
ledger: uniqueness on `(principal, request_id)`, an operation-identity tuple of
`api_version`/`service`/`method`/`request_sha256`, a single non-suspending
first-writer transaction, and normalized durable outcomes.
[ADR-0044](0044-persisted-activity-contract-references.md) fixes the shape a
frozen, host-declared contract takes: an immutable row whose whole tuple is its
identity, referenced by the work it admitted, with resolution treated as an
admission filter rather than a failure outcome.
[ADR-0046](0046-effect-evidence-admission-and-outcome-identity.md) fixes that no
effect may start before its intent record commits, which is the only source of
negative knowledge — the same problem one layer up, at the request boundary,
where a committed start whose acknowledgement is lost must be distinguishable
from one that never happened.

## Decision

Introduce the **workflow bundle**: the immutable, host-installed admission
contract for one workflow. It is what a non-console start names, and it is what
authorizes both the start and every later read of the resulting run.

### A bundle is installed by the host process, never over the wire

Registration is a host-process capability. `store::bundle_repository::install`
is the only writer; no RPC installs, edits, or removes a bundle. An embedding
host declares its bundles at startup, exactly as it records its extension
contracts under ADR-0044, and a remote principal can only start a bundle it is
already authorized for.

The alternative was a `RegisterBundle` RPC. Rejected: it would let an
authenticated caller install arbitrary Lua into the execution authority, which
is a far larger grant than starting a workflow the host chose to offer, and it
would put the "host-installed" property of a bundle at the mercy of whoever
holds a transport credential.

### A bundle's name and version resolve to exactly one row

`workflow_bundles` freezes name, version, the `name@version` qualified selector,
the definition it starts, its declared input contract and that contract's
digest, and the canonical sorted array of principals authorized to start it.
Update and delete triggers make a row immutable.

ADR-0044 makes the whole frozen tuple `UNIQUE` so that a changed descriptor
becomes a *second* row rather than redefining the first. A bundle cannot do
that: a caller selects one by name and version, so that pair must resolve
unambiguously. `(bundle_name, bundle_version)` is therefore unique on its own,
and installation compares the whole frozen tuple against the installed row:
identical is idempotent and returns the existing row, anything different is
refused as a redefinition. Changing a bundle means installing a new version.

Identity is decided by definition *content*, not by the definition's minted
identifier, because a host that restarts mints a fresh UUID for unchanged
source. Without that rule every restart would look like a redefinition.

An empty authorized-principal array is not a wildcard. There is no wildcard: a
bundle installed without principals is inert. Fail-closed is the only reading of
an authorization set that cannot be produced by a configuration mistake.

### An unknown bundle and an unauthorized one are the same answer

A start naming a bundle that does not exist, and a start by a principal that
bundle does not authorize, both return `not_found` with a byte-identical
message. Enumeration through `ListWorkflowBundles` returns only the bundles the
calling principal may start, and the authorization predicate is inside the
query rather than a filter applied to rows already read.

This follows the rule ADR-0032 established for run identifiers (decision 820)
and that `authorize_run_lineage` already implements: an identifier is never
bearer authority, and a refusal must not become an existence oracle. Reporting
`permission_denied` instead would be more informative to a legitimate caller and
would also tell an illegitimate one exactly which bundles a host installed.

### A bundle-admitted run is owned by its admitting principal

`bundle_run_admissions` records one row per non-console start: the run, the
bundle that admitted it, the authenticated principal, the owning request-ledger
row, and the admission time. It is written in the same transaction as the run,
its first event, and the ledger row.

`authorize_run_lineage` now consults it first. A run whose admission names
another principal projects as the same non-leaking `not_found` an absent run
gives, through `GetRun`, `WatchRun`, and `follow_run` alike. Without this a
non-console run would remain unowned, which is the third consequence above and
the one a green suite would never have surfaced.

That check is armed by composition, not by dispatch: `authorize_run_lineage`
fails open — returning an ungated result — when its `run_service` was built with
a null bundle repository. **Every composition that serves the run *read* surface
therefore attaches one, whether or not it routes the bundle *start* surface.**
The two are independent, and conflating them is the specific way this decision
can be silently defeated: refusing `StartBundleRun` on a transport does nothing
to refuse `GetRun` on that transport against a run admitted over another
transport into the same database. A bundle-admitted run carries no console link
by schema fence, so console lineage cannot stand in for the missing check —
`lineage->linked_` is false and the run projects ungated. The loopback listener
composition is pinned by a durable listener-composition test for exactly this
reason, as the console axis already was.

Two schema triggers make the separation structural rather than incidental: a
bundle admission is refused on a console-linked run, and a console link is
refused on a bundle-admitted run. "Without creating a console session" therefore
becomes a durable property of the run, not a property of the code path that
happened to create it. A third trigger *compares* the admission's principal
against the referenced `rpc_requests` row and aborts on mismatch — it does not
rewrite the value, and a future editor must not weaken it into a derivation: an
admission can never claim an identity the authenticated request was not made
under, and the insert fails rather than being silently corrected.

Migration 0027 adds the fourth: the admitted principal must appear in the frozen
bundle's `authorized_principals_json`, tested with the same `json_each`
membership shape the authorized-bundle page query uses. Identity and
authorization are distinct claims, and 0026 made only the first structural. The
admission row is the read-authorization target for the run, so an admission
recorded for a principal the bundle never authorized would durably grant read
access to a run that principal was never allowed to start. Every other invariant
on these tables is structural precisely so a second call site cannot weaken it;
this one is too, rather than living only in `run_service::start_bundle_run`.

### The reserved input namespace

A bundle's declared input contract is a bounded declaration — `schema_version`,
a `required` object mapping top-level field names to JSON type names, and a
boolean `additional_properties` — and deliberately not a general schema
language. Adopting one is a separate decision; what admission needs today is a
check that is total, deterministic, and cheap enough to run before any effect.

Independently of the contract, caller input may not carry a key in Centurion's
reserved namespace at any depth: any key beginning with `centurion.`, plus the
exact key `console_session_id`. A workflow reading a reserved key is therefore
reading something only the host could have written, and a non-console start
cannot smuggle console identity into the durable input a workflow later reads.

This is defense in depth, and it is worth being precise about what it does and
does not do. Console authority today is established solely by
`console_run_links` and the guards built on it, so a spoofed identifier in the
input grants nothing on its own. The guard's value is that it makes the absence
of console authority in a non-console start *structural*: no future component
can start trusting an input field and quietly become an escalation path,
because the field can never have been caller-supplied.

### Only a deterministic refusal is durable

Every deterministic refusal of a well-formed identified start commits a `failed`
ledger row under that identity — an unknown or unauthorized bundle, an input the
contract does not accept, and a reserved key alike. Retrying the same identity
and input replays exactly that refusal; retrying it with changed input is an
idempotency conflict rather than a second decision. This is the rule migration
0015 already established for deterministic console rejections.

Refusals that are *not* deterministic decisions about a request must not commit:
a missing principal, and a host that is not accepting. This distinction is
load-bearing at the accepting-to-draining boundary. A host that refuses a start
because it is draining has decided nothing about that request, and committing a
durable failure would make the identity permanently unusable — the submission
would be lost rather than retried. A drain refusal is therefore transient by
construction, which is the contract the on-demand host lifecycle work must
honor.

A malformed *host-installed* contract is neither: it is a host defect, reported
as `internal` and committing nothing, so a corrected installation is not
shackled to a durable refusal the host caused.

### The surface lives on RunService and declares a capability

`StartBundleRun` and `ListWorkflowBundles` are appended to `RunService`, which
already owns run admission, the ledger identity, and the inspect/follow surface
a caller needs next. `WorkflowService` is a console-scoped definition-visibility
surface — every one of its requests takes a `console_session_id` — and is
therefore the wrong home for an explicitly non-console operation.

Both operations declare the capability key `centurion.workflow.bundles`,
resolved by a probe that reads the live bundle schema. A deployment that has not
wired the surface answers `nullopt` and the operation fails closed, so a client
learns that support is absent instead of inferring it from the Protobuf
declaration — the same honesty the transport specification already records for
`ListAgentTurns` and `WatchAgentTurn`.

## Alternatives considered

- **Reuse `StartRun` with a bundle field.** Rejected: it would change the
  meaning of an existing message within a versioned package, and it would leave
  the ungated definition-identifier path in place beside the gated one.
- **Put bundle registration and listing on `WorkflowService`.** Rejected: that
  service is console-scoped in every request it defines, and it has no server
  implementation to extend. Reaching for it would either widen it to two
  identity models or require a console session for a non-console start.
- **Make the whole frozen tuple the bundle's unique key, as ADR-0044 does for
  contracts.** Rejected: an activity *pins* the contract row it resolved, so two
  rows sharing a qualified name are unambiguous. A caller names a bundle by
  `name@version`, so two such rows would make selection ambiguous.
- **Report `permission_denied` for an unauthorized principal.** Rejected above:
  it makes a refusal an existence oracle for the host's installed bundles.
- **Add a `retired_at` column now so a later lifecycle can use it.** Rejected as
  speculative. Bundle rows are immutable like `workflow_definitions`; retirement
  is separate mutable state and belongs in its own table with its own decision.
- **Store the input contract as an opaque blob.** Rejected: a diagnostic must be
  able to name the field that was missing or mistyped, which requires the
  contract to be structured text.
- **Adopt full JSON Schema.** Rejected for this milestone: it is a dependency
  and a semantics decision of its own, and it is not needed to admit or refuse
  the inputs a bundle declares today. The contract carries an explicit
  `schema_version` so a richer language can supersede it.
- **Validate the input but leave reserved keys alone.** Rejected: a contract
  that admits additional properties would then admit `console_session_id`, and
  the absence of console authority would depend on nobody downstream ever
  trusting an input field.
- **Commit a durable refusal for a drain-boundary rejection.** Rejected: it
  destroys the retry the boundary rule exists to preserve.

## Consequences

An embedding host installs its bundles at startup and receives durable rows;
reinstalling unchanged bundles is idempotent, so a restart converges. Offering a
changed workflow, or a changed authorization set, is a new bundle version rather
than an edit — strict, and deliberately so, because a bundle is an authorization
contract and an edited one would silently change what an installed name means.
The operational cost is real: widening access to an existing bundle requires a
version bump, and a lifecycle that wants softer retirement or grant semantics
must add its own state alongside these immutable rows.

Non-console runs gain an owner, which narrows an existing surface: a run created
through the bundle path is no longer readable by every authenticated principal.
Runs created through the pre-existing `StartRun` path are unaffected and remain
on the ungated baseline surface; closing that is separate work, because
`StartRun` has no bundle to authorize against.

Migration 0026's downgrade aborts while any bundle or admission row exists,
because a run admitted by a named principal cannot be re-expressed as an unowned
baseline run without widening who may inspect it. A database that never
installed a bundle downgrades, reapplies, and keeps every identity it had.

Two separate things are decided per transport, and this decision keeps them
separate on purpose.

*Arming the bundle start surface* — routing `StartBundleRun` and
`ListWorkflowBundles` — is wired to the owner-only Unix listener and to the
shared `dispatch_*` boundary every transport routes through. The loopback TCP
listener, the in-process adapter, and the remote TLS listener do not arm it;
their clients resolve `centurion.workflow.bundles` to `nullopt` and are refused,
which is the honest answer for a transport that never wired the surface.

*Enforcing bundle ownership* — projecting another principal's bundle-admitted
run as `not_found` on `GetRun`, `WatchRun`, and `FollowRun` — is required of
**every** transport that serves the run read surface, including the ones that do
not arm the start surface. Runs are admitted into one database, and a transport
that cannot create a bundle run can still read one. The loopback TCP listener
therefore composes a `bundle_repository` even though it routes no bundle method.

The in-process adapter takes the strict posture on both axes it serves: its
`GetRun`, `WatchRun`, and `FollowRun` all enforce the admission owner against
`run_service::embedded_principal`. Trust in that transport governs
*authentication* — the principal is asserted rather than proven — and does not
widen *authorization*. Anything else would leave the same caller with three
answers for one run, since its `FollowRun` already routes through the armed
local path.
