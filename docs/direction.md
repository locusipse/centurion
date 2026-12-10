# Centurion direction (moved)

This document was split by layer on 2026-12-07. Each heading below is kept so
old links resolve, and says where its content lives now.

- Why Centurion exists, for whom, in what order, its non-goals and
  positioning: the products repository, in
  [centurion/prd.md](https://github.com/locusipse/products/blob/main/centurion/prd.md),
  [centurion/positioning.md](https://github.com/locusipse/products/blob/main/centurion/positioning.md)
  and [centurion/open-questions.md](https://github.com/locusipse/products/blob/main/centurion/open-questions.md)
  (private).
- What Centurion does: [spec.md](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md).
- How it is built: [architecture.md](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md).
- Why a choice was made: [the ADR index](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md).

## Status and scope

Product intent: the products repository's
[centurion/prd.md](https://github.com/locusipse/products/blob/main/centurion/prd.md).
Behaviour, construction and decisions: the three documents above.

## Implementation status

Now in [spec.md §Implementation status](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#implementation-status).

## Direction

What Centurion is: [spec.md §Scope](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#scope) and the PRD. The
engine-boundary test: [architecture.md §Boundary with the engine](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md#boundary-with-the-engine).
Repository roles: the workspace guide's repository table.

## Decisions

Now ADRs ([ADR-0058](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0058-centurion-consumes-centurion-engine.md),
[ADR-0062 to ADR-0070](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md#index); ADR-0059 to ADR-0061 proposed),
with the behaviour in [spec.md](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md); provider order and parked work are
in the PRD.

## Model-call activity

Now in [spec.md §Model-call activity](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#model-call-activity).

## Backends

Now in [spec.md §Backends](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#backends).

## Capabilities and grants

Now in [spec.md §Capabilities and grants](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#capabilities-and-grants)
and [ADR-0063](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0063-effects-reach-the-world-through-granted-capabilities.md).

## Lua activities and retries

Now in [spec.md §Lua activities and retries](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#lua-activities-and-retries)
and [ADR-0064](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0064-capability-call-retries-and-memoization.md).

## The effect log

Now in [spec.md §The effect log](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#the-effect-log).

## Secrets and retention

Now in [spec.md §Secrets and retention](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#secrets-and-retention) and
[ADR-0065](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0065-secrets-stay-out-of-lua-and-off-disk.md).

## Where files live

Now in [architecture.md §Where files live](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md#where-files-live)
and [ADR-0066](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0066-where-lua-files-and-the-authoring-skills-live.md).

## Tool calls

Now in [spec.md §Tool calls](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#tool-calls) and
[architecture.md §Tool calls from the daemon era](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md#tool-calls-from-the-daemon-era).

## Evals

Now in [spec.md §Evals](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#evals).

## Live view

Now in [spec.md §Live view](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#live-view) and
[ADR-0070](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0070-one-run-event-stream-with-two-clients.md).

## CI for agent loops

The product shape is in the PRD; the behaviour is
[spec.md §Running in CI](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#running-in-ci).

## First slice: PR triage loop

Now in [spec.md §PR triage loop](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#pr-triage-loop) and
[ADR-0068](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0068-pr-triage-treats-pull-request-content-as-untrusted.md);
its priority is in the PRD.

## Build loop

Now in [spec.md §Build loop](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#build-loop).

## Human gates

Now in [spec.md §Human gates](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#human-gates).

## Loop authoring skills and agent

Now in [spec.md §Loop authoring skills and agent](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#loop-authoring-skills-and-agent),
[ADR-0066](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0066-where-lua-files-and-the-authoring-skills-live.md) and
[ADR-0067](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0067-agent-written-loops-are-checked-and-pinned.md).

## Specs, attachments and submission

Now in [spec.md §Specs, attachments and submission](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#specs-attachments-and-submission)
and [ADR-0069](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0069-amendments-arrive-at-the-step-boundary.md).

## Spec loops and comparing methodologies

In the PRD; the behaviour is the last paragraph of
[spec.md §Specs, attachments and submission](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#specs-attachments-and-submission).

## Archived runs as benchmarks

Now in [spec.md §Archived runs and re-runs](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#archived-runs-and-re-runs).

## Metrics and context views

Now in [spec.md §Metrics and context views](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#metrics-and-context-views).

## Parked

The design notes are in [architecture.md §Parked designs](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md#parked-designs);
what is parked is in the PRD.

## Engine constraints

Now in [architecture.md §Engine constraints](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md#engine-constraints).

## Open questions

Design questions: [spec.md §Open questions and gaps](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#open-questions-and-gaps).
Product questions: the products repository's open questions for Centurion and
Planar.

## Gaps

Now in [spec.md §Open questions and gaps](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#open-questions-and-gaps).

## Invariants

Now in [spec.md §Invariants](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#invariants).

## Cross-references

Now in [spec.md §Specialized documents](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#specialized-documents) and
[architecture.md §Decisions](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md#decisions).
