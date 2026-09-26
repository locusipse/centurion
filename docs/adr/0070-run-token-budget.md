# 0070 — A run's token ceiling is enforced per attempt, and only a trusted vendor can spend it

- Status: accepted
- Date: 2026-09-26
- Author: Claude Code agent, Centurion task 6601 (plan 1045 M2)
- Accepted-by: Operator, Centurion task 6601
- Accepted-on: 2026-09-26
- Ratification: independent
- Ratification-evidence: decision:1151

## Context

Tech spec D12 (provider-process activities) requires the following:

- A trusted vendor's reported usage settles the run budget on the terminal
  object.
- A trusted vendor's attempt that ends without usage stays reserved until
  reconciliation settles it at the reserved maximum.
- An untrusted vendor's usage is observed, not settled.
- A limit request against an untrusted vendor refuses admission.

ADR-0043 made run resources durable: the budget is frozen per run, projected
into `run_resource_budgets`, reserved per attempt at claim, and settled once.
That ADR deliberately left tokens out: "a requested token or cost ceiling is
refused before admission unless the selected adapter declares trustworthy
accounting for it". Three facts follow from what exists today:

1. **`token_limit` can never be admitted.** Runtime policy accepts the key
   (it is one of the eleven fingerprinted settings). The resolver then
   refuses it unless `token_accounting_ == trustworthy`, and nothing sets
   that. The budget snapshot has exactly six keys and no token key. The
   store's snapshot validator requires exactly six, and it recomputes the
   fingerprint with `token_limit=none` hard-coded.
2. **"The selected adapter" is not known when the policy is resolved.**
   Trust is a property of one vendor on one host: its configuration
   (`usage_trusted`), its probed version, and whether its stream carries
   usage. A run is admitted long before any attempt picks a vendor.
3. **The claim cannot see tokens.** The claim SQL reserves bytes from
   canonical lengths. Only the provider handler knows the request's
   `limits.token_limit`, and only the handler knows what the vendor reported.

Provider usage already reaches two places. It is in the result
(`result_json.usage`) and in the ledger (`command_executions.usage_json`).
Neither place is a budget.

## Decision

**The run's ceiling comes from runtime policy.** `token_limit` is admitted
as the root run's token ceiling. It is no longer refused for lack of a
host-wide trustworthy adapter, because trust is checked where it is known,
per attempt (below).

- The budget snapshot gains a seventh key, `tokens`, present only when
  `token_limit` is set. A snapshot without it keeps exactly the six keys it
  has today, so existing runs and fingerprints are unchanged.
- The store validator accepts 6 keys, or 7 keys with `tokens`. It
  recomputes the fingerprint with the real `token_limit`.
- `run_resource_budgets` gains `token_ceiling` (null means unbounded) and
  `tokens_used`.

This amends ADR-0043's token clause: the refusal moves from policy
resolution to the attempt, where the selected adapter is known.

**Reservations live in their own table.** Tokens get
`activity_attempt_token_reservations`, one row per attempt, charged against
the root run.

- It is a separate table from the byte reservations, because the two settle
  at different times. Bytes settle when the worker records completion.
  Tokens settle when the handler reads the terminal object, and may stay
  uncertain after the byte row is settled. ADR-0043's fence trigger forbids
  any update to a settled byte row, so the two cannot share one.
- Statuses and fencing mirror ADR-0043: `reserved`, `uncertain` or
  `settled`, settled once. A settled row records `tokens_used`, a `basis`
  (`reported` or `reserved_maximum`), its evidence, and `settled_at`.

**The provider handler enforces it, before anything spawns.** After the
workspace resolves, and only when the root run has a token ceiling or the
request carries `limits.token_limit`:

- An untrusted vendor is refused as `provider.usage_untrusted`. A run
  ceiling is itself a limit request. Letting an untrusted vendor spend
  inside a bounded run would make the ceiling unenforceable, which is the
  exact case ADR-0043 refused.
- A trusted vendor reserves `limits.token_limit`. Without one, it reserves
  the fallback ADR-0043 uses for bytes: the ceiling divided by the
  activity-concurrency ceiling.
- The reservation is admitted only when the following fits within the
  ceiling:

  ```
  tokens_used + (every reserved or uncertain reservation) + this request
  ```

  Otherwise the attempt is refused as `provider.budget_exhausted`.
- A refusal writes no ledger row and spawns nothing. It fails the activity;
  it does not stop the supervisor (compare task 6938).

A run with no ceiling, and a request with no limit, reserve nothing. Their
usage is observed in the result and the ledger exactly as today.

**Settlement follows D12.** After the launch:

- **Trusted, usage reported:** the row settles at the reported total
  (input + output + cache read + cache creation), with basis `reported`.
  A total above the reservation is charged in full and marked as an
  overrun. Refusing the settlement would hide real spend that has already
  happened, and the run's next reservation is then refused.
- **Trusted, no usage, termination known:** the process group was reaped
  or confirmed gone, so nothing more can be spent. This covers timeout,
  crash, `unproven`, cancellation and output limit. The row settles at the
  reserved maximum, with basis `reserved_maximum`. This is D12's
  "reconciliation" performed at the one moment its evidence (a dead group)
  is in hand.
- **Termination unconfirmed, or the daemon died mid-attempt:** the row
  stays `reserved` or becomes `uncertain`, and is charged at the reserved
  amount. Recovery settles it at the reserved maximum after the survivor
  check (task 6589, alongside task 6940).
- **Never spawned** (the workspace lease was held, the attempt could not be
  prepared, or the CLI could not start): the row settles at 0 with basis
  `reported`. The supervisor's own answer is that nothing ran, and holding the
  reservation would only starve the run.
- **Untrusted, no limit in play:** there is no row. Usage is observed only.

**Trust is decided per vendor.** `providers.<vendor>.usage_trusted` sets it
when configured. When unset, it defaults to trusted exactly when the version
probe admitted the vendor: its version is inside the pinned range whose
stream shape, usage included, the adapter was validated against by recorded
captures. An explicit `false` makes a vendor untrusted whatever its version.

## Consequences

- `token_limit` becomes usable, but only by runs whose token spend flows
  through trusted provider attempts. Other activities consume no tokens and
  are unaffected.
- `resource_ceiling::token_accounting_` and the resolver's refusal are
  removed. `shared_budget`'s in-memory token accounting keeps its tests,
  but it is not the durable path.
- A migration adds two columns to `run_resource_budgets` and creates the
  token reservation table, with its own same-root and settlement-fence
  triggers. The down migration drops them.
- New refusal classes: `provider.usage_untrusted` and
  `provider.budget_exhausted`.
- Overruns are possible, because a vendor CLI has no hard token cap. They
  are recorded, never hidden. Afterwards the ceiling refuses new
  reservations rather than bounding a single attempt.
- Recovery-time settlement at the reserved maximum depends on the survivor
  check (6589). Until then, an interrupted trusted attempt stays charged at
  its reservation. For the budget this is equivalent, since the ceiling
  counts it either way; only the settled/uncertain distinction waits.

## Alternatives considered

- **Reserve tokens at claim, like bytes.** The claim SQL would need the
  contract's trust and the request's limit. Trust is host configuration, not
  a contract property, so it would mean a new contract column changing
  contract identity. It would also mean parsing provider input in generic
  claim SQL. Rejected.
- **Add token columns to the byte reservation row.** ADR-0043's settlement
  fence aborts any update to a settled row, and tokens can still be
  uncertain after bytes settle. The fence would have to be weakened.
  Rejected.
- **Keep `token_limit` host-wide and gated on a host flag.** A host with one
  trusted and one untrusted vendor could not state which one the ceiling
  binds. Rejected.
- **Treat untrusted usage as advisory inside a bounded run.** ADR-0043
  already rejected advisory ceilings.
