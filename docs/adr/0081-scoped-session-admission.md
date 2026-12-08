# 0081 — Scoped session admission for authored Colours workflows

- Status: accepted
- Date: 2026-12-08
- Author: Codex, workspace work item 49
- Accepted-by: the owner
- Accepted-on: 2026-12-08
- Ratification: independent
- Ratification-evidence: the owner's instruction to merge and continue after review of the proposal in [Centurion PR #70](https://github.com/locusipse/centurion/pull/70)

## Context

Workbench has taken the Colours brief through Forma and used Centurion's
authoring skill to produce fresh Lua. A disposable local run verified the
dependency and the three-way join with effect-free children. Live execution
is still confined to the host-owned workflow under
[ADR-0073](0073-bounded-impulsor-session-calls.md). A control run installed a
bundle requesting `session.run` and the ordinary start path refused the grant.

The next milestone needs a live run of the exact authored workflow with
narrow authority, plus evidence that Explorer and Workbench can associate
with that run. [Workbench requirements](https://github.com/locusipse/products/blob/main/product-workbench/prd.md)

## Decision

Add an explicit local submission path for the Colours fixture. Keep the
generic grant refusal and reuse the private session runtime and its
`centurion.session_run@1` activity. The first slice uses existing Codex
profiles and prepared disposable guests. The fixture and the caller's
approved run configuration select the profile, guests, budgets and task
slots. Lua may request a task from that set. The host constructs its
canonical session request from approved configuration and checks any
caller-supplied fields against it.

**Freeze the submission.** Stage the root and all child bundle definitions,
the spec and acceptance attachments, and the expected run input into a
private snapshot. Capture digests of the bytes that will be used. Define the
allowed definition inventory, entry point and task slots before starting
the workflow. The host loads from the snapshot. Acceptance evidence names
the snapshot, Centurion build and resulting engine run. Changing a reviewed
input requires a fresh submission.

**Preflight before launch.** Use the checks in
[ADR-0067](0067-agent-written-loops-are-checked-and-pinned.md). Validate
sandbox loading, candidate definitions, activity contracts, and the
requested scope and budget. Drive the candidate with fake sessions through
the dependency, join, and a negative path. Return the preflight result and
estimated cost range before a live run. The local fixture policy bounds
time, evidence size, session count, and concurrency. Missing gates or a
scope mismatch stop the run before a guest launches.

**Check each dispatch.** Bind the private runtime to one admitted root and
its owned children. Check owned lineage, definition identity, task slot,
activity contract, and configured guest before starting an effect. Each
slot permits one dispatch for this admission, even when Lua supplies
different keys or the engine retries an attempt. The native activity
retains its existing once-only call and receipt confirmation. Keep slot
admission in the private runtime for this slice, with a new database
reserved exclusively for each launch and a read-only history path after
exit. A process loss leaves evidence to inspect. Launching again requires a
fresh admission and fresh guests.

**Retain review evidence.** Link the run and each attempt to its receipt,
recording and output files. Keep the terminal feed and retained history
available through the established Explorer paths. Workbench independently
checks file bytes, ordering, distinct attempts, overlap and join receipts.
It records simulated or blocked stages as such and captures the replay video
from the retained run.

## Alternatives considered

- Register the session capability on the ordinary CLI. That would require a
  broader authorization and recovery contract across all bundle callers.
- Teach the existing native Colours workflow to accept additional inputs.
  That would exercise the fixture while skipping execution of the authored
  workflow.

## Verification and consequences

Before using live guests, exercise the exact authored candidate through the
new path with fake sessions and verify that mutated snapshots, unapproved
slots or definitions, repeated dispatches under different keys, and
unowned runs cannot start a session. Verify an ambiguous outcome never
redispatches. Preserve the ordinary CLI grant-denial control. Then run the
ordered case and the three-way case with real Codex guests through the same
admission path and retain independently graded evidence and an Explorer
demo.

This adds a local Colours admission path. General workflow submission,
portable admission, and additional fixture or provider policies remain
separate decisions.
