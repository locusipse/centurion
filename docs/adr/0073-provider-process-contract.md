# 0073 — The provider process contract: how a vendor agent CLI runs as a Centurion activity

- Status: accepted
- Date: 2026-09-27
- Author: Claude Code agent, Centurion task 6606
- Accepted-by: Claude Code agent, Centurion task 6606
- Accepted-on: 2026-09-27
- Ratification: self

## Context

Plan 1045 made vendor agent CLIs (`claude`, `codex`) a Centurion activity
family, `provider.agent.<vendor>`. Its behaviour was decided in pieces:

- the provider tech spec's decisions D1–D16;
- ADR-0066 through ADR-0072, each settling one question the implementation
  raised;
- the operator decisions recorded in Planar (1150–1156).

A consumer who wants to know what a provider activity promises should not
have to reassemble that from a dozen documents. This ADR is the one place
that states the contract as shipped. It introduces nothing new: each clause
names where it was decided.

## Decision

**Identity and admission**
- The family is `provider.agent.<vendor>@1`, one descriptor per configured
  vendor (D1). It is registered by the daemon from the `providers`
  configuration document (ADR-0067).
- Its effect is `at_most_once`, and it requires `process.provider.agent`
  (D7). A workflow may call it only if its installed bundle grants that
  capability (ADR-0068), on top of the host's authorization.
- In the `containerised` topology the descriptor is known but never
  authorized. A request is a terminal authority violation, never a missing
  executable (D3).

**Where it runs**
- The input names a registered workspace identity, never a path. The
  identity is resolved as the principal that admitted the run, so another
  principal's workspace reads as missing (D13).
- The launch holds that workspace's exclusive lease. Contention fails
  `workspace_busy` without queueing (D13, ADR-0059).
- The child's environment is closed. The credential arrives only under the
  vendor's own variable. HOME and TMPDIR are per attempt, and the operator's
  vendor state directory is attached (D5, ADR-0067).
- Vendor argv is built from structured input. `tool_access` maps to Claude's
  allowed-tools list and Codex's sandbox mode, and that mapping is pinned in
  the input schema digest (D10).

**Which vendor versions run**
- Each vendor's `--version` is probed once at startup against a pinned range
  (D15). An unavailable vendor stays registered, and its launches are
  refused before spawn with no ledger row: `version_unsupported` if the
  version is out of range, `spawn_failed` if it reported none.

**How an attempt ends**
- The class comes from the parsed vendor stream, not the exit status:
  - `succeeded`: a terminal object reporting success was parsed. It wins
    over whatever happened after it.
  - `blocked`: the vendor refused credentials or a rate limit. This is
    detected on the vendor's first retry announcement, and the run is
    stopped then rather than waiting out its backoff (D8, ADR-0069).
  - `unproven`: the process exited 0 without a terminal object (D9).
  - `vendor_error`, `timeout`, `output_limit`, `cancelled`, `spawn_failed`.
  - `termination_unconfirmed`: a force kill could not confirm the process
    group gone. It outranks everything but `blocked`.
- Success must be provable from the RETAINED transcript. When the byte
  ceiling cut the transcript, the terminal fields are re-derived from what
  was kept.

**What is recorded**
- Every launch leaves a `provider_agent` row in the command execution
  ledger. The row names the projected provider policy entry and its digest
  (ADR-0065).
- An unconfirmed termination records its ending under the real class but
  keeps the workspace lease and the attempt directory for the survivor
  check (ADR-0072).
- The transcript is staged scrubbed of the credential. Its digest covers the
  scrubbed bytes (D6, ADR-0071). Every string returned or persisted is
  scrubbed of the whole value, the `first8***last4` masked form, and the
  prefix.

**What it costs**
- Under a run token ceiling or a `limits.token_limit` request, only a
  trusted vendor may run (D12, ADR-0070). It reserves before spawn, and the
  reservation settles as follows:
  - reported usage settles at that amount;
  - a launch that never spawned settles at 0;
  - no usage with the group known gone settles at the reserved maximum;
  - an unconfirmed termination stays reserved.

**Reconciliation**
- The attempt is `at_most_once`. After a daemon crash the attempt is never
  simply repeated. Recovery applies the provider proof rule (task 6589):
  - no intent: retry;
  - intent without an identity checkpoint: retry;
  - terminal evidence: accept completion;
  - otherwise: wait for resolution, and run the survivor check
    (`classify_process_ownership`) before any replacement dispatch. The
    survivor check also releases what an unconfirmed termination kept.
- That rule depends on adopt-or-reap (task 5817) and is not yet
  implemented. Until it lands, an interrupted provider attempt stays parked,
  with its lease and token reservation held. That is the safe direction.

**Test-only behaviour**
- The fixture vendor is a separate test binary. Nothing test-only is
  compiled into shipped binaries (D16). Where a class needs a condition a
  real launch cannot produce on demand, the test injects an outcome through
  a seam: `recorded_launch::runner`, or `prepared_launch::finish`.

## Consequences

- A consumer reads one document to learn what a provider activity will and
  will not do. The ADRs it cites remain the record of how each clause was
  decided.
- The one clause not yet implemented is the recovery proof rule (6589). It
  is stated here as a pending commitment, with the behaviour that holds
  until then.

## Alternatives considered

- **Leave the contract spread across the tech spec and seven ADRs.**
  Accurate, but not something a consumer can act on. Rejected.
