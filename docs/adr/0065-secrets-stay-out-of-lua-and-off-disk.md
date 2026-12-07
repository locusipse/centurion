# 0065 — Credentials never enter Lua, and redaction happens at the capability boundary

- Status: accepted by the owner on 2026-12-07, recording a decision made on 2026-12-06 (see Decided)
- Date: 2026-12-07
- Author: Claude Code agent, documentation conformance of 2026-12-07, from the decisions recorded in direction.md
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: centurion pull request #35, which brought this ADR in as accepted and which the owner merged on 2026-12-07 after instructing that decisions already made be recorded as accepted
- Decided: 2026-12-06, products `centurion/inbox/2026-12-06-open-questions-settled.md` §Secrets and the effect log, carried into centurion `docs/direction.md` §Decisions row "Secrets" and §Secrets and retention by centurion pull request #29 (merged 2026-12-06)

## Context

Every capability call is recorded with its input and output (engine
ADR-0032). Process execution and HTTP need credentials. The design of
2026-12-05 proposed the effect log as the single place where secrets are
redacted. The owner replaced that on 2026-12-06. This ADR records the
decision in the ADR set; it decides nothing new.

## Decision

- **Credentials never enter Lua.** The capability injects them.
- **Redaction happens at the capability boundary,** before anything is
  written, so a secret never lands on disk.
- **Retention is a per-run setting.** The default keeps everything locally.
- **Who may read a run is deferred** until there is a shared server.

## Alternatives considered

- **The effect log as the single place where secrets are redacted** (proposed
  2026-12-05). Replaced: a secret would be written first and redacted later.

## Consequences

- Each capability must define what it redacts. Those rules are not designed
  yet ([spec](../spec.md#open-questions-and-gaps)).
- [ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md)
  (proposed) applies this to `process.exec`.

## References

- [spec.md](../spec.md#secrets-and-retention).
