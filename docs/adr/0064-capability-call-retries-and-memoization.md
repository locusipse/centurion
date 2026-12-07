# 0064 — Retries restart the activity, and finished capability calls are memoized

- Status: accepted by the owner on 2026-12-07, recording decisions made on 2026-12-06 (see Decided)
- Date: 2026-12-07
- Author: Claude Code agent, documentation conformance of 2026-12-07, from the decisions recorded in direction.md
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: centurion pull request #35, which brought this ADR in as accepted and which the owner merged on 2026-12-07 after instructing that decisions already made be recorded as accepted
- Decided: 2026-12-06, products `centurion/inbox/2026-12-06-open-questions-settled.md` (§Retries, §More than one model call in a Lua activity, §Safety of an agent-written Lua activity), carried into centurion `docs/direction.md` §Lua activities and retries by centurion pull request #29 (merged 2026-12-06)

## Context

A Lua activity runs once per attempt and is not replayed (engine ADR-0031). A
retry therefore has to say what happens to the capability calls an earlier
attempt already made. The owner answered this on 2026-12-06, and the answers
were recorded in the products inbox and in direction.md §Lua activities and
retries. This ADR records them in the ADR set; it decides nothing new.

## Decision

1. **The activity is the retry unit.** A retry starts the activity's Lua from
   the top. Attempts and backoff are configurable per activity.
2. **A finished capability call is memoized by default, whatever the
   capability.** On a retry it returns its recorded result.
3. **A call can be marked fresh,** and then runs again on a retry.
4. **An unfinished call counts as never started.**
5. **A call that changes something outside can be marked once.** If its
   outcome is unclear, it first runs a check the author supplied. Without a
   check, the activity parks or fails. The run sets which is the default, and
   a call can override it. The overall default is park, with a timeout that
   turns into a fail. A run with nobody watching, such as CI, sets fail.
6. **A capability carries its own default.** Clock, file read and a model call
   default to run again. A capability that changes something outside defaults
   to once. Process execution defaults to once; the Claude and Codex
   activities mark their calls as fine to run again.
7. **A memoized call is matched by its position in the activity's call order
   plus its input.**
8. **Latency comes from each call's own record.**
9. **The effect log keeps every attempt.**
10. **A run that doesn't store payloads still memoizes,** from memory while
    the run is alive. After a crash, a finished call that defaults to run
    again runs again, and a finished once call with no stored result parks or
    fails. It is never run a second time blindly.
11. **Which failures to retry is the author's choice.** An activity can fail
    as not retryable; the platform sets no rule beyond that.
12. **Safety of an agent-written Lua activity** comes from its grants, its
    timeouts and memory limits, and a dry run against fake capabilities
    before it runs for real. No human approval is required for a new
    activity.

## Alternatives considered

The owner's answers of 2026-12-06 replaced three points of the day before:

- **A safe-to-repeat declaration per capability that the activity inherits.**
  Replaced by per-call options (fresh, once) over per-capability defaults.
- **Memoizing as opt-in per capability.** Replaced by memoizing by default.
- **Not resuming a failed activity partway.** Replaced by memoized calls,
  which let a retry carry on from where it failed.

## Consequences

- A retry does not pay twice for a model call it already made.
- An activity author who calls something that changes the world must think
  about once and its check.
- The engine side (memoizing from records, retention) is engine ADR-0031 and
  ADR-0032.

## References

- [spec.md](../spec.md#lua-activities-and-retries).
- centurion-engine: ADR-0031, ADR-0032
  ([index](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/README.md)).
