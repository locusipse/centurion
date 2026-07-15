# 0014 — Redacted chat-agent lineage ledger

- Status: accepted
- Date: 2026-07-14

## Context

The console contract already correlates an accepted input with a workflow run,
and ADR-0013 records which authoritative transcript entries were selected for
the run's `agent.run` activity. Inspection still cannot explain the logical
agent session, ordered provider attempts, usage consumption, or which terminal
model effect led to a response or notice. The landed model code classifies
provider failures and normalizes completed streams, but there is not yet an
executable router or model/tool loop.

Copying prompts, transcript content, raw provider failures, or response bodies
into an audit-oriented lineage ledger would create competing authorities and a
new secret-retention surface. Conversely, treating schema presence as runtime
readiness would enable chat before the lifecycle actually executes.

## Decision

Add a reversible durable lineage ledger for logical `agent_sessions`, ordered
`model_attempts`, append-only `model_effects`, and append-only `model_usage`.
Every agent session is uniquely owned by one `agent.run` activity and its
ADR-0013 context snapshot. Model attempts and effects use gap-free ordinals.
Effects record only stable classifications, provider correlation identifiers,
finish reasons, and SHA-256 digests of accepted content; they never retain
prompt text, response text, reasoning, tool arguments/results, credentials, or
raw provider errors. Usage stores non-negative counters and latency and is
aggregated against the session's frozen attempt/token ceilings.

Expose a typed, command-neutral repository API that records lifecycle facts and
returns an authorized inspection aggregate spanning the console turn, workflow
run, activity, context snapshot, agent session, attempts, effects, usage, and
terminal transcript outcome. Missing optional lifecycle rows are reported as
explicit incomplete links; contradictory or broken durable links fail closed.
No Protobuf method is added because the current console wire contract has no
detailed lineage-inspection operation.

The daemon's `agent_sessions`, model-routing, and model/tool-loop readiness
probes remain unavailable until concrete runtime components execute the entire
lifecycle. Queryable tables and repository methods are not readiness evidence.

## Alternatives considered

- Store complete prompts and model responses in the lineage tables. Rejected
  because `console_entries`, activity results, and ADR-0013 authority references
  already own those values and because duplication expands secret exposure.
- Infer attempts from activity attempts. Rejected because activity lease retries
  and provider/model failover are distinct orderings.
- Add a console RPC immediately. Rejected because repository/domain inspection
  satisfies the current slice without expanding the accepted wire contract.
- Delay all lineage persistence until the router lands. Rejected because the
  durable lifecycle seam and inspectable invariants are prerequisites for safely
  integrating that router.

## Consequences

Chat lineage can be audited after restart without reconstructing facts from log
messages, and retry/failover ordering plus budget consumption have one durable
representation. Inspection deliberately cannot reproduce prompt or response
content from this ledger alone; it follows authorized authority references.
The future agent runtime must use the repository lifecycle API before readiness
can be enabled and must keep provider diagnostics redacted before persistence.
