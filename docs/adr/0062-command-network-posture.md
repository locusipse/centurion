# 0062 — Network posture is recorded authorization, not containment

- Status: accepted
- Date: 2026-09-24
- Author: Claude Code agent, Centurion task 6586
- Accepted-by: Claude Code agent, Centurion task 6586
- Accepted-on: 2026-09-24
- Ratification: self

## Context

A supervised command can reach the network. Planar's plan 983 task 5801 asks
that agent-run commands be network-off by default, and that the places where
enforcement is policy-level rather than namespace-level be written down instead
of assumed.

Host-native, Centurion has no mechanism to stop a child opening a socket. The
child runs as the daemon's uid, in the daemon's network namespace. There is no
sandbox, no namespace, no firewall rule — and ADR-0061 deliberately delivered
none of that.

So the honest question is not "how do we enforce this" but "what can we
truthfully record, and how do we keep the record from implying more than it
says".

## Decision

### The ledger records the posture a command was ADMITTED under

`command_executions.network_access` is `none` or `outbound`. It answers *was
this command supposed to reach the network* — which is what an audit, a policy
review and an incident reconstruction actually need.

**It does not answer whether the command could.** A row reading `none` means no
network capability was declared or granted; host-native the child could still
open a socket and nothing would stop it. This is stated in the migration, on
the enum, in the data model and here, in the same spirit as ADR-0058's
insistence that the pinned working directory is not a filesystem boundary.

A record that quietly implied containment would be worse than no record: the
next reader would make a trust decision on it.

### `command` is network-off; `provider_agent` declares outbound

A workflow's own command has no business reaching the network unless something
says so, so the restrictive value is the default. A provider agent declares
`outbound` and names the existing `network.outbound` capability, because
reaching a model endpoint is the whole point of that process — an agent whose
posture said `none` would be a lie in the other direction.

### The column defaults to the restrictive value, and is not nullable

A row written without an explicit posture — by an older writer, or a path that
forgot — reads `none`. An execution nobody authorized for the network is the
safe reading; NULL would create a third state meaning "unknown", and every
reader would have to decide what to do with it. Most would guess.

### The posture lives in the store, not in the supervisor

`centurion.exec` runs processes and genuinely cannot enforce network access. A
`network_` field on `command_request` would be a field that does nothing, and
an unenforced field on a security-shaped API invites exactly the assumption
this ADR exists to prevent. The posture sits with `command_kind`, in the layer
that decides and records policy.

## Consequences

- An audit can ask what a command was authorized to reach, per execution,
  without inferring it from the activity contract.
- When a topology arrives that CAN enforce this — a namespace, a sandbox
  profile, a separate uid — the declared posture is already the thing to
  enforce, and the column becomes evidence of containment rather than only of
  intent. That change belongs to that topology's ADR, not this one.
- Until then, a host-native deployment's network posture is advisory, and
  nothing in the schema, the docs or the tests claims otherwise. The tests
  deliberately assert what the ledger says and assert nothing about what a
  command could reach.
