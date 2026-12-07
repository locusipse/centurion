# Centurion direction (moved)

This document was split by layer on 2026-12-07. Each heading below is kept so
old links resolve, and says where its content lives now.

- Why Centurion exists, for whom, in what order, its non-goals and
  positioning: the products repository, in
  [centurion/prd.md](https://github.com/locusipse/products/blob/main/centurion/prd.md),
  [centurion/positioning.md](https://github.com/locusipse/products/blob/main/centurion/positioning.md)
  and [centurion/open-questions.md](https://github.com/locusipse/products/blob/main/centurion/open-questions.md)
  (private).
- What Centurion does: [spec.md](spec.md).
- How it is built: [architecture.md](architecture.md).
- Why a choice was made: [the ADR index](adr/README.md).

## Status and scope

Product intent: the products repository's
[centurion/prd.md](https://github.com/locusipse/products/blob/main/centurion/prd.md).
Behaviour, construction and decisions: the three documents above.

## Implementation status

Now in [spec.md §Implementation status](spec.md#implementation-status).

## Direction

What Centurion is: [spec.md §Scope](spec.md#scope) and the PRD. The
engine-boundary test: [architecture.md §Boundary with the engine](architecture.md#boundary-with-the-engine).
Repository roles: the workspace guide's repository table.

## Decisions

Now ADRs ([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md),
[ADR-0062 to ADR-0070](adr/README.md#index); ADR-0059 to ADR-0061 proposed),
with the behaviour in [spec.md](spec.md); provider order and parked work are
in the PRD.

## Model-call activity

Now in [spec.md §Model-call activity](spec.md#model-call-activity).

## Backends

Now in [spec.md §Backends](spec.md#backends).

## Capabilities and grants

Now in [spec.md §Capabilities and grants](spec.md#capabilities-and-grants)
and [ADR-0063](adr/0063-effects-reach-the-world-through-granted-capabilities.md).

## Lua activities and retries

Now in [spec.md §Lua activities and retries](spec.md#lua-activities-and-retries)
and [ADR-0064](adr/0064-capability-call-retries-and-memoization.md).

## The effect log

Now in [spec.md §The effect log](spec.md#the-effect-log).

## Secrets and retention

Now in [spec.md §Secrets and retention](spec.md#secrets-and-retention) and
[ADR-0065](adr/0065-secrets-stay-out-of-lua-and-off-disk.md).

## Where files live

Now in [architecture.md §Where files live](architecture.md#where-files-live)
and [ADR-0066](adr/0066-where-lua-files-and-the-authoring-skills-live.md).

## Tool calls

Now in [spec.md §Tool calls](spec.md#tool-calls) and
[architecture.md §Tool calls from the daemon era](architecture.md#tool-calls-from-the-daemon-era).

## Evals

Now in [spec.md §Evals](spec.md#evals).

## Live view

Now in [spec.md §Live view](spec.md#live-view) and
[ADR-0070](adr/0070-one-run-event-stream-with-two-clients.md).

## CI for agent loops

The product shape is in the PRD; the behaviour is
[spec.md §Running in CI](spec.md#running-in-ci).

## First slice: PR triage loop

Now in [spec.md §PR triage loop](spec.md#pr-triage-loop) and
[ADR-0068](adr/0068-pr-triage-treats-pull-request-content-as-untrusted.md);
its priority is in the PRD.

## Build loop

Now in [spec.md §Build loop](spec.md#build-loop).

## Human gates

Now in [spec.md §Human gates](spec.md#human-gates).

## Loop authoring skills and agent

Now in [spec.md §Loop authoring skills and agent](spec.md#loop-authoring-skills-and-agent),
[ADR-0066](adr/0066-where-lua-files-and-the-authoring-skills-live.md) and
[ADR-0067](adr/0067-agent-written-loops-are-checked-and-pinned.md).

## Specs, attachments and submission

Now in [spec.md §Specs, attachments and submission](spec.md#specs-attachments-and-submission)
and [ADR-0069](adr/0069-amendments-arrive-at-the-step-boundary.md).

## Spec loops and comparing methodologies

In the PRD; the behaviour is the last paragraph of
[spec.md §Specs, attachments and submission](spec.md#specs-attachments-and-submission).

## Archived runs as benchmarks

Now in [spec.md §Archived runs and re-runs](spec.md#archived-runs-and-re-runs).

## Metrics and context views

Now in [spec.md §Metrics and context views](spec.md#metrics-and-context-views).

## Parked

The design notes are in [architecture.md §Parked designs](architecture.md#parked-designs);
what is parked is in the PRD.

## Engine constraints

Now in [architecture.md §Engine constraints](architecture.md#engine-constraints).

## Open questions

Design questions: [spec.md §Open questions and gaps](spec.md#open-questions-and-gaps).
Product questions: the products repository's open questions for Centurion and
Planar.

## Gaps

Now in [spec.md §Open questions and gaps](spec.md#open-questions-and-gaps).

## Invariants

Now in [spec.md §Invariants](spec.md#invariants).

## Cross-references

Now in [spec.md §Specialized documents](spec.md#specialized-documents) and
[architecture.md §Decisions](architecture.md#decisions).
