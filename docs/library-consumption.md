# Centurion library consumption

## Status and scope

Accepted Centurion-only runtime-extraction design, governed by
[ADR-0041](adr/0041-embeddable-runtime-and-registered-extensions.md). Inspection
baseline: `9ed54f31`, 2026-09-06; working tree clean before this proposal.
Source and existing tests were inspected before implementation. Public runtime
composition is now owned by `src/lib/runtime/` as `centurion::runtime`; its
module name remains `centurion.daemon` while source-consumption/package export
work is completed in the following milestone. The stock host owns command-line
policy, signal handlers, and exit policy.

This document owns integration boundaries and delivery gates. Workflow replay
semantics remain in [workflow-engine.md](workflow-engine.md); runtime architecture
in [tech-spec.md](tech-spec.md); wire authority in [transport.md](transport.md).

## Implementation status

| Capability | Status | Evidence / delta |
|---|---|---|
| Embeddable lifecycle | Built | `src/lib/runtime/engine.cppm`: initialize/running/shutdown and caller stop token; the stock daemon remains a thin process host. |
| Registered activities | Partial | `src/lib/activity/activity.cppm`: type/effect/coroutine callback registry; context exposes store claim type; no public abstract extension contract or version/schema descriptor. |
| Durable workflow execution | Built | `src/lib/workflow/`, `src/lib/lua/`, existing workflow tests; reuse rather than create another runner. |
| Consumer-selected workflow admission | Partial | Versioned definitions exist; `WorkflowService` exposes get/list, not registration. Console-derived agent authority is not general headless admission. |
| Reusable protocol client | Partial | Run stubs and client composition live under `src/cmd/cli/`; extract from presentation without importing daemon execution. |
| Library-only runtime build | In progress | Runtime composition has moved to `src/lib/runtime/`; independent source-consumer target publication follows this extraction. |
| Dependency/resource packaging | Partial | Public module file sets exist; no supported runtime/client package export. Engine defaults migrations to source checkout; shared dependency composition needs proof. |
| Effectful Lua extensions | Planned | `src/lib/lua/lua.cpp` activity binding fixes effect to `pure`, one attempt, and no timeout. |
| On-demand shared host | Planned | Existing continuous/once modes do not establish exclusive startup, idle retirement, or submission/drain negotiation. |
| Headless-agent extension | Planned | Existing model/tool loop is not a complete external agent-process adapter. |

## Architecture

```text
planar-execute -> Centurion client -> local service -> integration host
                                                    | runtime library
                                                    | registered extensions
                                                    | durable Lua workflows
                                                    v
                                              Centurion state

Planar coordination extension -> planar / planar-agent CLI -> Planar state
```

The host owns process lifetime. The runtime owns engine composition and durable
execution. An extension supplies an activity implementation through the public
abstract interface. The client owns no Lua VM, scheduling, or execution database.
Stock `centuriond` and a Planar-specific host exercise the same runtime.

### Extension contract

The public contract covers descriptor, execution, and reconciliation. Final C++
signatures are a first-milestone deliverable. Registration transfers ownership
and closes before effectful recovery/admission. Capability checks and descriptor
validation precede execution; results are validated before durable acceptance.
Recovery distinguishes proven completion, safe retry, and unknown outcome.
No generic retry may repeat an ambiguous workspace mutation or agent attempt.

Persist exact contract identity with commands. Establish a migration and legacy
mapping if existing activity rows cannot represent that identity. Frozen builtin
workflows retain their engine/version semantics. Expand the Lua host under a new
compatibility version so effect policy comes from validated registered metadata,
not a caller-controlled assertion that an operation is pure.

### On-demand lifecycle

One startup owner holds an OS-backed lock per canonical profile/state identity.
Waiters join readiness with a bounded deadline and verify protocol, configuration,
and extension compatibility. Readiness follows registration and required recovery.
The lifecycle is starting -> accepting -> draining -> stopped. Admission and
entry into draining share a serialized decision boundary. Rejected or uncertain
submissions retry with the same durable request ID after reconnect.

An idle timer is configurable; 60 seconds is a proposed initial default.
Runnable work, active effects, and unresolved reconciliation keep the host alive.
Durably parked user interactions may survive shutdown. Retry timers keep the
initial host alive until due; shutdown across autonomous timers requires a real
external wake mechanism. Client disconnection is not workflow cancellation.
Shutdown drains owned work under explicit limits; forced termination records no
invented success and leaves uncertain effects for recovery.

### Source consumption

Separate runtime/client targets from executable options. Audit unconditional
dependencies, global cache settings, target-name collisions, and transitive
module requirements. Build against a compatible pinned compiler/libc++/language
configuration, including the C++23 Centurion/C++26 Planar boundary. Use a pinned
release archive with hash and checked-in dependency cache, following repository
vendoring policy. Resolve migrations without the original source checkout.

A separately installed CMake package and prebuilt ABI distribution are later
packaging options; first prove source consumption in an independent build.

## Existing Planar work

| Existing plan | Disposition proposed for this work |
|---|---|
| 905 — daemon lifecycle refactor (done) | Reuse its facade and lifecycle separation; do not reopen. |
| 980 / 982 — coding authority / file mutation | Audit relevant effect, authority, and recovery tasks before implementing headless capabilities. Do not require all native editing features for library extraction. |
| 983 / 984 — contained commands / recovery | Coordinate subprocess containment and ambiguous effects; avoid a second process supervisor with conflicting semantics. |
| 985 / 986 — lifecycle/release and deferred work | Reuse applicable verification; retain unrelated work separately. |
| 990 / 995 — Unix console parity and verification | Current HEAD serves console methods. Reuse remaining transport tests, especially drain and reconnect. Full console parity is not automatically a prerequisite for the minimal run client. |

No old task is marked complete based on this inspection. The 109 previously
listed todo tasks and 14 open questions need targeted reconciliation, not blanket
abandonment. Plans live under `project:centurion`; the new plan records this
proposal's milestones without duplicating the old task graph.

## Delivery milestones

1. **Freeze the consumption contract.** Review ADR-0041, map affected accepted
   ADRs, finalize extension ownership/concurrency/versioning and headless admission.
   Gate: each public boundary, compatibility rule, and old-plan dependency is
   explicit; resolve transport and resource-policy choices below.
2. **Extract runtime and build boundary.** Public runtime under `src/lib/`, thin
   stock daemon, executable-independent targets and relocatable resources.
   Gate: independent consumer configures/builds with both CLI and daemon disabled,
   starts a fixture runtime, and shuts it down; existing lifecycle tests pass.
3. **Register an external implementation.** Export abstract interface, adapt to
   workers, enforce frozen descriptors and compatible Lua effect admission.
   Gate: separately authored module executes through normal durable workflow
   dispatch; duplicate/missing/version mismatch, exceptions, cancellation, restart,
   replay without repeated effects, and destruction-after-drain are exercised.
4. **Extract client and workflow admission.** Typed client, definition bundle
   registration, authenticated non-console start, inspect/follow/cancel/interact.
   Gate: no store/Lua/runtime dependency in client; authorized start and response
   replay survive lost acknowledgement; mismatched input is refused.
5. **Add on-demand host policy.** Startup ownership, readiness/compatibility,
   admission/drain race, idle retirement and reconnect.
   Gate: racing callers start one host; submitting during retirement loses no
   acknowledged work; caller death leaves execution alive; parked interaction
   survives restart; timer behavior and bounded shutdown match policy.
6. **Prove Planar integration.** Pinned source consumption, a thin extension host,
   one Planar workflow, and a fake headless-agent activity before real providers.
   Gate: task/run correlation, claim heartbeat, exactly one coordinated terminal
   outcome, crash reconciliation, and evidence collection work across both state
   stores. Planar removes its Lua execution path only after workflow inventory,
   activity mapping, compatibility and acceptance parity are verified.

Milestones 2 and 3 establish library consumption. Milestones 4–6 establish the
intended product integration; extraction alone does not make that integration ready.

## Open design choices

- Choose the minimum local transport and supported operations from implemented
  service coverage; prefer existing owner-only Unix transport where sufficient.
- Choose a descriptor version representation and treatment of missing extensions
  during recovery, including whether unrelated compatible runs may proceed.
- Choose per-attempt handler factories versus shared concurrent instances and
  specify which executors may invoke execution/reconciliation.
- Choose packaged migration directory versus embedded immutable migration assets.
- Define provider CLI adapters' containment, credentials, global budget accounting,
  and process-tree reconciliation before allowing real agent effects.
- Choose the Planar-side host binary name and the owner of claim heartbeat and
  terminal reconciliation; avoid two independent owners of one claim.

## Invariants

1. One Lua engine and one durable execution authority, both in Centurion.
2. Registration is implementation availability, not invocation authorization.
3. Module boundaries are not process boundaries or native-code sandboxes.
4. Durable identity survives host restart; native objects do not.
5. Replay never silently adopts a different activity contract.
6. No client disconnect, daemon exit, or process exit code establishes task success.

## Cross-references

- [ADR index](adr/README.md)
- [Daemon composition map](../src/cmd/daemon/README.md)
- [Data model](data-model.md)
- [Roadmap](roadmap.md)
