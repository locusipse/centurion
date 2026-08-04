# 0040 — Capability-gated workspace mutation and contained execution

- Status: proposed
- Date: 2026-08-03

## Context

[ADR-0020](0020-durable-read-only-workspace-tool-boundary.md) froze Centurion's
first workspace-backed tool boundary. It established that a workspace is a
stable daemon-owned identity for one operator-approved canonical root and
revision; that mount visibility is process visibility and never model
authorization; that only the daemon executes tools; that containment is enforced
by retained open handles rather than by validating a path string; and that an
interrupted effect whose completion cannot be proven fails closed rather than
being repeated. It exposed exactly one definition, `workspace.read_file.v1`,
with effect class `idempotent_read` and capability
`filesystem.workspace.read`, and it explicitly declined to introduce a
write-capable tool or authorize shell, Git, process, network, environment,
credential, or secret access.

That boundary is now the constraint on Centurion's stated product direction. An
agent that can read a file but cannot change it, compile it, or test it can
never observe the consequence of its own reasoning. Every iteration of a coding
loop must cross a human, so the durable-workflow machinery that exists to run
long autonomous work has nothing autonomous to run. `docs/roadmap.md` Phase 6's
reference coder/reviewer workflow is unreachable for the same reason: a coder
role with no write authority produces nothing for a reviewer to review.

The obvious remedy — give the agent a shell in the project directory — is
unavailable for reasons this project has already decided. The daemon holds a
read/write bind of the operator's project, a bind carrying the loopback bearer
token, and the SQLite volume. The GAP-005 "Tool isolation" section of
`docs/gap-analysis.md` already registers the capability vocabulary that a real
answer must use, and records under GAP-005
that the broader sandbox, secrets, network, resource, and process-tree policy is
an open P0. ADR-0039 established that a model request crossing the frozen
authority boundary is a terminal outcome, not a repairable protocol defect.

Three properties of the repository as it stands are load-bearing for this
decision and were verified rather than assumed:

1. The shipped runtime image is `debian:trixie-slim` plus `util-linux`. It
   contains no compiler, no `git`, no `cmake`, and no `ninja`. A build or test
   command cannot execute inside `centuriond` as shipped. `git` is absent from
   *every* stage of the daemon Dockerfile, not only the runtime stage, and is
   not a vendored dependency — the vendoring convention covers source archives
   of libraries, not host executables. The `git.local.read` capability therefore
   inherits the operator's own `git` in the host-native topology and has no
   executable at all in the containerized one. How that is resolved is left
   open; this decision does not resolve it.
2. The daemon cannot create a sibling container. No Docker socket is mounted
   anywhere in the repository, no capabilities are added, and the entrypoint
   drops privilege with `--no-new-privs`. ADR-0006 records that the entrypoint
   is deliberately not a general root command runner.
3. The single capability string is a literal in **three** DDL `CHECK`
   constraints — on `workspace_grants.scopes_json`,
   `tool_definitions.capability`, and `tool_calls.capability` — and is
   hard-coded in four SQL statement sites in the store: the grant insert and
   three authority queries that match it in both the grant and the
   definition or call. A partial unique index,
   `workspace_grants_one_active_principal_idx`, is not itself a capability check
   but constrains the shape any widening can take by permitting at most one
   active grant per `(workspace_id, principal)`. Two further C++ sites pin the
   string outside SQL: an exported store constant and the one-capability
   admission parser in the engine. The frozen limits struct has no parse site
   anywhere in the daemon. Adding a capability is a reversible migration and a
   decision, not a configuration change — and no configuration surface exists to
   change.

   (Citations in this record are by table, symbol, and section rather than by
   file line, because an accepted ADR is immutable while line numbers are not.)

Properties 1 and 2 together mean that contained command execution is not
deliverable in the installed containerized topology without a further decision
about images or sibling execution. That is a sequencing fact, not an
implementation detail, and this decision must account for it rather than defer
it silently.

## Decision

This decision **extends** ADR-0020. It supersedes nothing. Every invariant
ADR-0020 froze remains in force, and in particular: a session that is not
explicitly granted new authority receives exactly the surface it receives today,
which for the overwhelming majority of sessions is no workspace tool at all and
otherwise is `workspace.read_file.v1` alone. **No session gains any capability
by upgrade.** The read-only guarantee is not weakened, narrowed, or made
conditional; it is the default that new authority must be explicitly granted to
escape.

### Separately grantable capabilities

Workspace authority becomes a set of separately grantable capabilities drawn
from the closed vocabulary already registered in `docs/gap-analysis.md`, used
verbatim rather than respelled:

```text
filesystem.workspace.read      # exists today, unchanged
filesystem.workspace.write     # new
process.build                  # new
process.test                   # new
process.project_script         # new
git.local.read                 # new
```

`git.local.write`, `git.remote.push`, the `network.*` capabilities, and
`secret.use:<name>` are named by that vocabulary and are **not** authorized by
this decision.

Authority is never inferred. Not from a container mount, not from any process's
working directory, not from prompt text, not from the choice of model, and not
from possession of a workspace identifier — the daemon takes the workspace from
the frozen snapshot and never accepts a workspace identifier from model
arguments. A grant is an explicit operator act, separate from registering a
workspace and separate from selecting one.

One active grant row exists per `(workspace_id, principal)`, carrying a
validated, sorted, unique capability set. Widening authority creates a new grant
revision; it is never an in-place edit. The exact granted set, the workspace
revision, and the lowered limits freeze into the turn at admission, and full
authority is revalidated in the dispatch transaction before **every** new
effect. Revocation therefore takes effect before the next effect rather than at
session end.

### Three effect classes, with recovery derived from the class

`tool_definitions.effect_class` admits three values, and recovery behavior
follows mechanically from the class rather than from per-tool policy:

- `idempotent_read` — unchanged. A dispatch recovered without a terminal result
  is ambiguous and fails closed, exactly as ADR-0020 requires.
- `conditional_mutation` — a change to one file, gated on an exact expected
  preimage digest and recording an exact postimage digest. This is the only
  class whose completion can be **proven** after process loss. Recovery re-reads
  the target through the same handle-relative traversal: a digest matching the
  recorded postimage proves the mutation completed, and the canonical result is
  committed without rewriting; a digest matching the recorded preimage proves it
  did not take effect, and one fenced dispatch may proceed; **anything else,
  including a missing or unreadable file, is ambiguous and fails closed** for
  operator reconciliation.
- `opaque_effect` — a process execution. Its consequences are unknown to
  Centurion. A dispatch recovered without a terminal result is **never** repeated
  automatically under any circumstance and resolves to an operator-reconcilable
  ambiguous state.

Centurion does not claim exactly-once where completion cannot be proven. It
claims exactly-once only for `conditional_mutation`, only via digest proof, and
fails closed everywhere else.

The precise claim is **exactly-once observable effect**, not exactly-once
execution. One benign case separates them: a mutation whose new content is
identical to the current content has a postimage equal to its preimage, so an
interrupted instance of it is undecidable by construction and is resolved as
unattempted and re-dispatched. The re-dispatch writes bytes the file already
has. The file's content ends as intended, exactly once, and the model sees one
result; the write itself may have been performed twice. Where a mutation
actually changes content the two readings coincide, because a second attempt's
preimage check would fail. The qualified phrasing is used deliberately —
unqualified "exactly once" would over-claim by exactly this case.

The reconciliation policy is read from the value frozen into the call at
admission, never from current configuration, so a later configuration change
cannot retroactively grant an in-flight effect a retry affordance it was not
admitted with.

### Filesystem mutation is a structured conditional operation

The mutation surface is `replace-with-expected-digest` and `create-if-absent`.
The model supplies a normalized relative path, an expected preimage digest, and
the new content. It supplies no executable, no shell fragment, no redirection,
and no absolute path. Optimistic concurrency through the preimage digest is what
preserves an operator's concurrent work: a file the operator edited no longer
matches, and the mutation is refused with a conflict rather than clobbering it.

Deletion and non-UTF-8 writes are **excluded**. Deletion is excluded on
principle rather than for convenience: a deleted file leaves no digest that
distinguishes a completed deletion from an external one, which would force every
interrupted deletion into operator reconciliation and defeat the proof that makes
`conditional_mutation` safe.

Containment extends ADR-0020's primitive without altering it. Every hop is
opened relative to the previous directory handle with no-follow semantics; the
preimage is read, the temporary file is created, and the rename is resolved
against the already-open parent directory handle, so no pathname is ever
re-resolved after validation. Regular-file and single-link checks reject
hardlink farming, and temp-file-and-rename replaces the directory entry rather
than writing through an existing inode. Only regular files are writable.

### Command execution is policy-selected and contained

A command is selected by a policy identifier declared in validated startup
configuration, which fixes the absolute executable path and the argument prefix.
The model names the policy identifier and supplies a bounded argument tail. It
never supplies an executable path. There is no shell, no string concatenation,
no glob expansion, no redirection, and no chaining.

Every command runs with its working directory pinned to the frozen workspace
root resolved from the open root handle; a closed environment allowlist with no
inheritance of the daemon's environment and no credential passthrough; network
access off; bounded argv, environment, stdin, and per-stream stdout and stderr
with explicit truncation markers; a wall-clock deadline; and per-child resource
ceilings where the platform provides them. Each command runs in its own process
group, and deadline expiry or cancellation terminates the **entire group** with
`SIGTERM`, a bounded grace period, then `SIGKILL` — terminating only the
immediate child would orphan a build's compilers. Command supervision runs on a
dedicated bounded path, never the blocking pool that serves reads, so a long
build cannot starve every read in the daemon.

**Pinning the working directory is not filesystem containment for the child, and
this decision does not claim it is.** In the host-native topology a spawned
command runs as the daemon's own uid, with the daemon's own filesystem
privileges, and with no namespace, chroot, mount restriction, or LSM policy
between it and the rest of the host. It can reach the operator's home directory,
the bind carrying the loopback bearer token, the SQLite volume, and another
registered workspace. What is enforced by construction is upstream of the child —
the model cannot choose the executable, supply a path, compose a shell fragment,
or name a workspace. Once an operator-approved executable is running, enforcement
is **policy-level only**: it rests on the operator having approved a command that
does not do this. The per-child resource ceilings bound CPU, memory,
descriptors, and process count; none of them is a filesystem boundary. This is
recorded as a consequence to be advertised truthfully, not a gap to be closed by
wording, and it is one of the two reasons the isolation topology is
load-bearing.

Two commands must not run concurrently in one workspace: they corrupt a shared
build tree in ways no digest detects. Command execution takes a durable
per-workspace exclusive lease, released on every termination path, whose owner is
recorded so a daemon that dies holding one resolves it through the same
`opaque_effect` reconciliation rather than through a timeout guess.

Git appears as inspection only, and the set is closed at exactly three
invocations: `status`, `diff`, and `diff --cached`. `log` and `show` are
excluded — history browsing does not serve the edit→build→test loop and it grows
both the result budget and the retention surface, since every tool result enters
model context. Inspection is routed **through the command executor** as fixed
argv, on the same spawn, containment, bounding, leasing, and audit path as build
and test, rather than through a dedicated implementation or a vendored Git
library: one execution path to secure and audit is worth more than a second that
can drift from it, and no new dependency is introduced. Centurion composes the
argv — including `--no-color` and `-c color.ui=false` — and no argv, flag,
pathspec, or revision reaches the executor from model output. No commit, branch,
reset, checkout, clean, stash, push, remote configuration, or credential access
is authorized.

The accepted consequence of that route is that **Git inspection is available
host-native only** until the containerized-execution decision lands: it depends
on the executor, and the runtime image ships no `git` binary in any stage.
Supplying one is part of that deferred decision. In the containerized topology
`git.local.read` is therefore not advertised, not granted, and not admitted, and
a request for it is a terminal authority violation — never a spawn failure and
never a runtime error about a missing executable. This is a stated availability
boundary, not a gap.

### Staged isolation topology, host-native execution first — mutation in both topologies

The staging line is drawn between **mutation** and **execution**, not between
the two topologies wholesale.

**File mutation ships in both topologies.** `filesystem.workspace.write` is
available host-native and containerized from the moment the mutation slice
lands. Nothing about mutation depends on the topology question: the daemon
already holds a read/write bind of the project in the containerized deployment,
mutation is performed by the daemon itself through handle-relative traversal
from the frozen root, and no child process and no toolchain is involved. There
is no evidence-based reason to withhold it from containerized deployments, and
withholding it would have made the narrower, better-proven authority hostage to
an unrelated image decision.

**Command execution is host-native first.** Contained execution is delivered for
the host-native topology, where the daemon forks the command itself. The
containerized topology gains no execution capability in that slice: no
`process.*` capability and no `git.local.read` is advertised, granted, or
admitted there, and an upgrade of an existing containerized deployment grants no
execution authority.

This staging is forced by the evidence, not chosen for convenience: the shipped
image cannot run a build, and the daemon cannot create a container to run one
in. Binding containerized execution to the same slice would make that slice
undeliverable until an unrelated decision landed, and the alternative — inflating
the daemon image with a full toolchain — widens the attack surface of the exact
process that holds the bearer token and the database.

The containerized-execution decision — a per-workspace execution container
versus a toolchain-bearing daemon image, and whether execution is delegated to a
separate surface rather than forked by the daemon — is deliberately deferred to
the operator-experience and release milestone, so that it is made against real
usage evidence from host-native execution rather than against speculation. That
deferral is the decision, not an absence of one.

This decision explicitly declines to change the installed workspace bind from
read/write. **A read-only model capability does not make a read/write container
mount safe against a daemon defect**, and adding write authority does not change
that mount's risk; it changes how much code runs near it. The mount-mode question
is recorded as open rather than resolved here.

### Default approval policy: session-level for mutation, per-class for commands

The first-run default is **session-level approval for file mutation, with each
command policy class gated separately**. The operator approves mutation once for
a session and the agent may then edit within its frozen budgets; each command
policy class — `process.build`, `process.test`, `process.project_script` —
carries its own gate, so approving builds does not approve arbitrary project
scripts.

The reasoning is that the two effect classes have different recovery
properties, so gating them identically is the wrong default in both directions.
A mutation is `conditional_mutation`: gated on an exact preimage digest, refused
rather than clobbering, provable after process loss, and visible as a diff. Its
worst case is bounded and reviewable, and per-operation approval for every edit
would produce exactly the approval fatigue that makes operators approve blindly
— which is worse than a well-chosen standing policy. A command is
`opaque_effect`: its filesystem consequences are unknown to Centurion, unbudgeted,
and in the host-native topology unconfined. That is the effect worth stopping to
look at, and its gate is per class rather than per session because the classes
differ in blast radius — `process.project_script` is the residual, broadest
class and should not inherit trust granted to `process.test`.

Per-operation approval for every mutation and standing policy with no mutation
gate both remain available as configuration. Only the default is decided here.
Destructive and externally visible operations continue to gate more strongly
than an ordinary edit regardless of mode.

A workspace capability appears in the health map only when it is configured, its
runtime path is operational, and it is authorized for the requesting transport
and principal. Clients fail closed and never synthesize a capability locally.
This replaces the current unconditional emission of workspace entries, adds the
per-tool keys that do not exist today, and gives the frozen limits struct its
first parse site.

### Authority violations remain terminal

ADR-0039 is unmodified and load-bearing. A model response naming a tool outside
its frozen snapshot, or requesting a capability its snapshot does not carry, is
`unauthorized_tool_call` or `unknown_tool` and terminates the owning turn. No
same-route repair request is sent and no effect is admitted. Adding capabilities
adds more ways to cross the authority boundary and therefore more paths into
that terminal outcome. **No new failure class is added to the same-route repair
allowlist**, and its exact membership is asserted by test so that a future change
cannot quietly make an authority violation repairable.

### Boundaries this decision does not cross

No new third-party dependency. No shell. No deletion, no binary writes, no Git
mutation, no remote operations, no credentials, no secrets reachable by an
agent, and no network egress from an agent-run command. No change to existing
wire field numbers. No second tool ledger — mutation and execution calls are
`tool_calls` rows under the existing generation-fenced, single-assignment
terminal contract. No relaxation of ADR-0020's rule that mount visibility is
not model authority.

## Alternatives considered

**Run commands inside the existing daemon container with added controls.**
Rejected for now. It is the cheapest option and has the best performance, but
the shipped runtime image contains no compiler, `git`, `cmake`, or `ninja`, so
it is not merely risky but currently non-functional for the build and test
commands that are the entire point. Making it functional means adding a
toolchain to the image that also holds the loopback bearer token, the SQLite
volume, and the read/write project bind — concentrating the blast radius of a
command defect precisely where it does the most damage. A staged approach
reaches the same capability without that concentration.

**Run each workspace's commands in a dedicated per-workspace execution
container.** Rejected as a near-term option, retained as the leading candidate
for the deferred containerized decision. It gives genuine namespace separation,
exposes only the workspace bind, and carries neither the token nor the database.
But the daemon has no Docker socket, no added capabilities, and runs under
`--no-new-privs`, so it cannot create a sibling container without being granted
exactly the kind of ambient host authority this decision exists to avoid.
Granting it is a larger decision than the feature it would serve, and it belongs
in its own ADR.

**Run every command in an ephemeral, per-command sandbox.** Rejected. It is the
strongest containment on offer — nothing survives a command — but it pays a
container start per command, which on macOS Docker Desktop is seconds against
build steps that are often faster than that, and it makes the durability story
worse rather than better: a crashed daemon leaves orphaned containers that
something must reap, adding a second lifecycle to reconcile at exactly the moment
the system is least healthy.

**Give the agent a shell in the workspace.** Rejected outright. It makes the
container mount, the working directory, and the model's own text into sources of
authority, which contradicts ADR-0020's central finding that ambient visibility
cannot prove principal, selection, revision, or grant. It also makes the set of
programs an agent can run unknowable without reading a transcript, where the
structured alternative makes it a property of operator configuration that can be
audited directly.

**Expose a general write tool taking a path and content, without a preimage
digest.** Rejected. It is simpler and it is what most agent harnesses do, but it
silently destroys an operator's concurrent edits in a dirty worktree, and it
forfeits the only mechanism by which an interrupted mutation's completion can be
proven after process loss. Optimistic concurrency is not a nicety here; it is the
foundation of the recovery contract.

**Express mutations as a patch format with hunks and context lines.** Rejected
for the first slices. A patch format is more token-efficient for large files, but
it introduces a parser, fuzzy-matching semantics, and partial-application states
between "applied" and "not applied" — precisely the ambiguity the digest proof
exists to eliminate. Whole-file replacement gated on a digest has exactly two
outcomes.

**Change the installed workspace bind to read-only, or to a narrower mode.**
Rejected as out of scope, and recorded as an open question rather than settled.
It would genuinely reduce what a daemon defect can reach, but it invalidates
every existing registered workspace's Compose projection, requires migrating
`mount_mode`, and changes the installed-stack lifecycle — and it would block
mutation entirely, since the daemon must write through that same bind. ADR-0020
chose read/write deliberately; reversing that choice deserves its own decision
rather than riding along with this one.

**Keep the read/write mount and treat capability gating as sufficient
protection.** Accepted only as the status quo, and named honestly rather than
justified. Capability gating constrains the model; it does not constrain the
daemon. A defect in the daemon's own path handling reaches the project whatever
the model was granted. This decision records that exposure explicitly instead of
implying that a read-only model surface makes the mount safe.

**Automatically retry an ambiguous post-dispatch mutation.** Rejected. Its
appeal is that a write with a known expected preimage looks idempotent, so
repeating it seems harmless. It is not: if the mutation had already landed, the
preimage no longer matches and the retry fails confusingly; if some third party
changed the file in between, the retry may apply the agent's change on top of an
unexamined state. The digest comparison distinguishes these cases exactly, so the
correct behavior is to prove which happened, and to fail closed when the
observation matches neither. ADR-0020 rejected automatic repetition even for a
pure read; a mutation deserves at least as much caution.

**Fail closed on every ambiguous mutation, without attempting the digest
proof.** Rejected as needlessly lossy. It is the safest possible rule and it is
what ADR-0020 does today, but with a recorded preimage and postimage the
common case is genuinely decidable, and forcing an operator to reconcile a
mutation Centurion can prove completed would make crash recovery so noisy that
operators would learn to dismiss it — which converts a safety mechanism into a
liability. The proof is used where it is exact; failing closed remains the
behavior everywhere else.

**Automatically re-run an ambiguous command.** Rejected. A build is usually
idempotent, and a test usually is, but "usually" is not a durability contract,
and Centurion cannot inspect a command to know which it is. A re-run of a
partially completed command can corrupt a build tree in ways no digest can
detect. This is precisely GAP-001's ambiguous-external-effect case, and the
project has already decided such effects reach an operator rather than an
optimistic retry.

**Use one coarse capability — a single `workspace.coding` or a write flag.**
Rejected. It is simpler to grant and simpler to explain, but it makes it
impossible to express the reviewer role the product spec requires and the
existing Phase 5 verification already names: a reviewer that may read and
inspect Git but may not write or execute. It also makes every future capability
addition a silent widening of every existing grant. `docs/gap-analysis.md`
already registers a granular vocabulary; adopting a coarse one would create a
second, conflicting source of truth for capability names.

**Invent capability names fitting this feature's shape — for instance
`process.workspace.execute` and `git.workspace.inspect`.** Rejected. They read
more consistently than the registered vocabulary, but the gap register owns
capability names, and a second spelling would drift from it. The registered
`process.build`, `process.test`, `process.project_script`, and `git.local.read`
are used verbatim.

**Allow one grant row per capability instead of a validated set on one row.**
Rejected. It maps more naturally onto individual grant and revoke operations, but
it requires relaxing the existing one-active-grant-per-principal unique index,
makes revocation a multi-row operation that can partially fail, and removes the
single place an operator can look to answer "what may this principal do to this
workspace?".

**Deliver mutation and execution together in one slice.** Rejected. Mutation is
deliverable in both topologies; execution is not. Binding them would make the
mutation capability hostage to an unrelated image decision, and would deny
operators the chance to gain experience with the narrower authority before the
broader one lands. This premise — mutation is deliverable in both topologies,
execution is not — is the one the Decision section adopts, and the two sections
agree.

## Consequences

An agent can perform real coding work — edit, build, test, iterate — inside one
explicitly selected workspace, and Phase 6's reference coder/reviewer workflow
becomes reachable for the first time. A reviewer role can be expressed and
enforced rather than merely intended.

This is the largest expansion of Centurion's blast radius to date, and it is now
explicit. A defect in path containment or command policy is a host compromise
rather than a wrong answer. The verification burden shifts accordingly:
adversarial filesystem fixtures with real symlinks, hardlinks, and mid-traversal
races; real process trees for termination and fork-bomb containment; and a crash
matrix extended to every new durable boundary. These are not optional
accompaniments to the implementation — they are the reason the implementation is
permissible.

Recovery gains a proof it did not have. `conditional_mutation` is the first
effect class in Centurion whose completion can be established after process loss,
and the digest comparison that establishes it is exact. Every other class keeps
failing closed, and ambiguity becomes an operator-visible reconciliation item
rather than an invisible retry.

Two topologies now diverge, but only in **execution**, and the divergence is
narrower than a first reading suggests. Both topologies gain file mutation.
Host-native deployments additionally gain command execution and Git inspection;
containerized deployments gain neither until the deferred decision lands. That
divergence must be advertised truthfully rather than papered over, which is why
capability advertisement had to be fixed first, and why proving that an upgraded
containerized deployment gained **no execution authority** — while correctly
gaining mutation — is among the most important regression guards in the feature.
The precision matters to the guard itself: a test asserting that containerized
deployments gained nothing at all would now fail against correct behavior, and a
test asserting only that "some capability appeared" would pass against a serious
regression. It asserts the exact set.

Several commitments follow. The capability vocabulary is now shared between the
gap register and the schema, so adding one is a migration, an ADR, and a
documentation update together. The frozen limits struct acquires a configuration
surface and therefore a validation obligation. Command policy becomes durable
state that a turn is admitted against, so a policy change cannot alter what an
in-flight turn was authorized to run. And the same-route repair allowlist becomes
an asserted invariant rather than an incidental list.

GAP-005 moves substantially: the escape, symlink-race, fork-bomb, output-flood,
and cancellation tests it requires arrive, as does the rule that generated
workflows cannot exceed the root run policy. It does **not** close. The platform
sandbox decision for macOS and remote targets, and the scoped secret-injection
criterion, remain open, and GAP-005 closes only if the deferred
containerized-execution decision lands with it. GAP-007 and GAP-008 move on the
grant and capability-set portion while remote principals, ACLs, credentials,
checkout policy, and artifact transfer stay open. GAP-011 moves on the
workspace-tool configuration parsing the register currently marks unimplemented.

Finally, this decision resolves what it can resolve on present evidence and
defers the rest explicitly rather than by omission.

**Resolved here.** The isolation topology is staged: mutation in both
topologies, execution host-native first, with the host-native executor forking
the command itself. Host-native child-process filesystem containment is accepted
as **policy-level trust** — see below. The default approval policy is
session-level for mutation with each command policy class gated separately.

**Deferred with a named venue.** The containerized-execution decision — a
per-workspace execution container versus a toolchain-bearing daemon image, and
whether execution is delegated to a separate surface rather than forked by the
daemon — is deferred to the operator-experience and release milestone so it is
made against real usage evidence rather than speculation.

**Also resolved here.** The installed workspace bind stays read/write with
capability gating — the reasoning ADR-0020 already applied, with the residual
that a daemon defect, as opposed to a model, could write outside what a grant
authorized, recorded as accepted. Deletion and non-UTF-8 writes are excluded
from the early slices: digests over text are what make completion provable, a
deleted file leaves no digest, and binary content defeats the legibility the
proof depends on. Git inspection is the three-operation set above, routed
through the command executor, host-native only. Host-native network enforcement
is policy-level and named as trust rather than containment.

**Still open, and not resolved by this record.** The attempt ordinal ceiling;
the retention default for command output and mutation records; and the
containerized half of the execution question — whether containerized execution
is delegated to a per-workspace execution container or run inside a
toolchain-bearing daemon image, which also determines how such a deployment
obtains a `git` binary. Each is recorded with its tradeoffs stated so the
operator decides it explicitly rather than inheriting it from an implementation.

### Host-native child-process containment is accepted as policy-level trust

This is a decision, not an unresolved caveat, and it is stated in the Decision
section above rather than buried here. In the host-native topology a spawned
command runs as the daemon's uid with the daemon's full filesystem privileges,
and pinning its working directory to the workspace root does not confine where
it writes. That exposure is **accepted**. No sandboxing dependency is introduced
to close it, and no separate decision record is opened for one; platform sandbox
policy — `seccomp`, `landlock`, or an equivalent — remains in the deferred
bucket where it already sat.

Two further exposures are accepted on exactly the same footing and for the same
reason. **Host-native network enforcement is policy-level**: no network
namespace is available to an unprivileged host-native daemon on Linux and macOS
has no equivalent, so a command declared network-free is trusted, not confined.
**The installed workspace bind stays read/write**: capability gating constrains
the model, not the daemon, so a defect in Centurion's own path handling could
reach the project regardless of what was granted. Neither is described as
containment anywhere in this design.

What this obliges instead is honesty at the surface. The enforcement level is
documented plainly wherever an operator grants or reviews a process capability,
not footnoted; the operator surface states that approving a command policy is an
act of trust in that executable; and the test suite asserts the enforcement level
actually claimed rather than asserting containment the platform does not
provide. An operator who needs stronger containment than trust runs the
containerized topology once the deferred execution decision lands, or does not
grant process capabilities.
