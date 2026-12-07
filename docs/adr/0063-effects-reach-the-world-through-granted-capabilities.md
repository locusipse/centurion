# 0063 — Effects reach the world only through capabilities the run was granted

- Status: accepted by the owner on 2026-12-07, recording decisions made on 2026-12-05 and 2026-12-06 (see Decided)
- Date: 2026-12-07
- Author: Claude Code agent, documentation conformance of 2026-12-07, from the decisions recorded in direction.md
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: centurion pull request #35, which brought this ADR in as accepted and which the owner merged on 2026-12-07 after instructing that decisions already made be recorded as accepted
- Decided: 2026-12-05 and 2026-12-06, products `centurion/inbox/2026-12-05-lua-activities-capabilities-and-effect-log.md` and `centurion/inbox/2026-12-06-open-questions-settled.md` (§Capabilities and grants, §The first capabilities, §More than one model call in a Lua activity), carried into centurion `docs/direction.md` §Decisions (rows "Effects", "Capabilities in the engine", "Model-call granularity") and §Capabilities and grants by centurion pull request #29 (merged 2026-12-06)

## Context

The engine gained a capability interface, grants on the run, Lua activities
and the effect log (engine ADR-0029 to ADR-0032, accepted 2026-12-06). Those
ADRs fix the engine's side. Centurion's side, which capabilities exist, who
implements them, and how a model call fits, was decided by the owner on
2026-12-05 and 2026-12-06 and recorded in direction.md and the products inbox
items named above. This ADR records those decisions in the ADR set; it decides
nothing new.

## Decision

1. **Three layers.** A workflow is deterministic Lua, frozen per run, and
   calls activities. An activity is where non-deterministic work happens: it
   may be Lua, run once per attempt and never replayed, and it may call other
   Lua scripts and the capabilities its run was granted. Capabilities are the
   native C++ layer, and the only code that touches the world. A workflow
   reaches a capability only through an activity.
2. **Every Centurion capability is implemented in Centurion.** The engine
   ships the interface and examples, and no capability of its own. Promoting
   a capability later to a third repository or into the engine is not
   decided.
3. **Each model call is one capability call**, recorded on its own in the
   effect log. An activity may prepare context, run functions and make more
   than one model call. The loop's decisions stay in the workflow: an
   activity does not decide what the loop does next.
4. **One name, two objects.** A capability has a name and the limits it
   understands. A grant belongs to the caller. Where ADR-0020, ADR-0040 and
   the engine's extension authorization say "capability" for a granted
   permission, read it as a grant of the capability with that name.
5. **The grant is on the run,** not on the capability. An activity can call
   exactly the capabilities its run was granted.
6. **One authorization rule.** Anything that uses a capability needs the run's
   grant for it, whether a Lua activity or a native one. A native activity
   that declares no capabilities is unaffected.
7. **A child run may only drop grants,** not narrow a grant's limits.
8. **The capability list to start from** is process execution, HTTP, file
   read and clock, with credentials handled inside process execution and HTTP.
   The first set, for the Claude and Codex activities, is process execution
   and clock. HTTP waits for the API adapter, and file read for the read-file
   tool. Nothing else stays in C++ for that slice: building the arguments,
   parsing the output and extracting usage and cost are Lua.

## Alternatives considered

- **Model calls, tool dispatch and the sandbox as native C++ activities**, the
  earlier direction. Replaced on 2026-12-05: a new provider adapter, tool or
  preparation step should be a Lua file that a person or an agent can write,
  with no rebuild.
- **One model call per activity.** Replaced on 2026-12-06: an activity may
  make several capability calls, and a model call gets no special rule. Each
  is still recorded on its own.
- **Grants that can be narrowed for a child run.** Not in this slice; a known
  limit for a build loop that fans out over different paths.

## Consequences

- What a run did to the world is the list of its capability calls in the
  effect log.
- Whether the rule that an activity does not decide the loop is enforced, for
  example by a call limit on a grant, is open
  ([spec](../spec.md#open-questions-and-gaps)).
- Changing a capability, its grants or the authorization rule needs an ADR.
- The detail of `process.exec` and `clock` is in
  [ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md)
  (proposed).

## References

- [spec.md](../spec.md#effects-workflows-activities-and-capabilities),
  [Capabilities and grants](../spec.md#capabilities-and-grants),
  [architecture.md](../architecture.md#boundary-with-the-engine).
- centurion-engine: ADR-0030, ADR-0031 and ADR-0032
  ([index](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)).
