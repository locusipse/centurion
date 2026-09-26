# 0068 — A workflow may call a capability-gated contract only if its installed definition grants that capability

- Status: accepted
- Date: 2026-09-25
- Author: Claude Code agent, Centurion task 6935 (plan 1045 M2)
- Accepted-by: Operator, Centurion task 6935
- Accepted-on: 2026-09-26
- Ratification: independent
- Ratification-evidence: decision:1150

## Context

An extension contract can require capabilities:
`activity_descriptor::required_capabilities_`. `provider.agent.<vendor>`
requires `process.provider.agent` (tech spec D7, task 6591). Today exactly
one thing checks that list: `extension::registry::authorize`, where the HOST
must grant a contract exactly its required capabilities before the contract
can be adapted and dispatched. That check is host-wide. Once a host has
authorized `provider.agent.claude`, every workflow it runs may call it.

Tech spec D7 assumed more: that provider activities are "admitted by workflow
policy like every activity", and a test-spec scenario requires that "a
workflow whose policy lacks the capability is refused ... with no ledger
row". Nothing implements that. A workflow definition carries
`capabilities_json`, but for the one kind that sets it (the interactive chat
workflow) it describes what the workflow *uses* (its activities and host API),
not what it is *allowed*, and nothing compares it with a contract's
requirements. Bundles install it as `{}`.

The gap matters most for exactly the contracts that need it. A provider
activity starts an agent that can edit a workspace, and Planar reaches it
through bundles. Host-wide authorization means that one bundle legitimately
granted provider access lets every other bundle on the host spawn agents too.

ADR-0040 fixed the principle this must follow: **authority is never
inferred, and a grant is an explicit operator act.** ADR-0047 made bundle
installation a host-process act, so what an installed manifest says is what
the operator installed.

## Decision

### The grant lives in the definition, and is written only by installation

A workflow definition gains an explicit, closed grant list: the capability
strings it may exercise through extension contracts. It is separate from the
existing "uses" description, so that describing a workflow never widens its
authority.

- A **bundle manifest** gains an optional `capabilities` array, each entry a
  string from the gap register's capability vocabulary, validated at install.
  An unknown capability, or one outside the register, fails installation by
  name (ADR-0055's posture). The host computes the bundle digests over the
  manifest as it already does, so changing what a bundle is granted is a new
  bundle revision, never an in-place edit.
- **Absent means none.** Every existing definition, and every bundle whose
  manifest names no capabilities, is granted nothing. Contracts that require
  nothing (today every contract except the provider family, `command.exec`
  included) are unaffected. Nothing gains authority by upgrade (ADR-0040).
- No RPC or Lua path writes the list. A workflow cannot grant itself.

### Checked when the contract is resolved, before anything is scheduled

The Lua contract resolver, which already turns
`workflow.activity(name, qualified_contract, input)` into a contract id and
effect, also compares the contract's `required_capabilities_` with the
running definition's grant list. A missing capability is a **terminal
authority violation** for the run, with a diagnostic naming the contract and
the missing capability (ADR-0040's "authority violations remain terminal").
It is not a retryable activity failure: no activity row, attempt, lease or
ledger row is written, and nothing is spawned.

Resolution is the right point because it happens once per call, during
evaluation, with both the definition and the descriptor in hand, and it
precedes scheduling. A check at dispatch would come after a durable activity
row exists, and the scenario requires none.

### Host authorization stays, and still comes first

`registry::authorize` is unchanged. A contract must be authorized by the host
AND granted by the definition: the host decides what may run on this machine,
and the installed definition decides which workflows may use it. Neither
implies the other.

### Replay

The grant list is part of the frozen definition, so replaying a run
re-resolves against the same grants and makes the same decision.
Re-installing a bundle with different grants is a different definition
revision; a run pinned to the old one keeps the old answer.

## Consequences

- A host can authorize the provider family for one bundle without every
  bundle gaining it.
- Planar's bundles must declare `process.provider.agent` in their manifests.
  That is an explicit, reviewable line in the consumer's repository.
- The interactive chat workflow and any non-bundle definition are granted
  nothing new; if one of them ever needs a gated contract, that is a
  decision to make then, not a default.
- Implementation touches the workflow definition schema (a migration adding
  the grant list), the bundle manifest schema, the Lua contract resolver and
  its tests. It does not touch the model-tool CHECK constraints (tech spec D7).

## Alternatives considered

- **Workspace grants (ADR-0040).** Per workspace and principal, and the
  natural home for "may this principal change this workspace". Rejected here
  because that vocabulary is enforced by three SQL CHECK constraints tech
  spec D7 says not to touch, and because the question is which *workflow*
  may start an agent, not only on which workspace. The two can compose later
  if both are wanted.
- **Keep host-wide authorization only**, recording that as a decision and
  amending the scenario. Simpler, but one legitimately granted bundle then
  grants every bundle the power to spawn agents.
- **Check at dispatch.** Rejected: a durable activity row already exists by
  then, contradicting the scenario's "no ledger row", and a refused call
  would look like a failed activity rather than a refused workflow.
