# 0071 — The session capability: agent command-line calls run in a virtual terminal through the impulsor library

- Status: accepted by the owner on 2026-12-07
- Date: 2026-12-07
- Author: Claude Code agent, triage of the session-runner inbox items of 2026-12-07, from the owner's decision recorded in the products inbox
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: the products pull request docs/triage-runner-items, which accepts the inbox items `impulsor/inbox/2026-12-06-impulsor-own-terminal-runner.md` and `centurion/inbox/2026-12-06-process-execution-through-impulsor.md`
- Decided: 2026-12-06 and 2026-12-07; the owner's decision in the session of 2026-12-07, recorded in products `impulsor/inbox/2026-12-06-impulsor-own-terminal-runner.md` and `centurion/inbox/2026-12-06-process-execution-through-impulsor.md`

## Context

Centurion's headless Claude Code and Codex backends launch command-line tools
([spec](../spec.md#backends)). A command-line tool can stall, ask for input or
print something its structured output leaves out, and today nothing sees
that. On 2026-12-06 the owner decided that these calls, and other agent
command-line tools of the same kind, are terminal commands that need
monitoring and sometimes input, and are not handed to whatever terminal the
system has (products `centurion/inbox/2026-12-06-process-execution-through-impulsor.md`).

That item left open where the runner lives. Every Centurion capability is
implemented in centurion
([ADR-0063](0063-effects-reach-the-world-through-granted-capabilities.md) §2;
Centurion PRD R53), while impulsor, which already starts and watches these
tools in a terminal for its scenario tests, is a separate repository and a
consumer of centurion-engine.

The owner settled it in the session of 2026-12-07, recorded in products
`impulsor/inbox/2026-12-06-impulsor-own-terminal-runner.md` and
`centurion/inbox/2026-12-06-process-execution-through-impulsor.md`:
impulsor becomes a library for terminal programs (start a program in a
virtual terminal, watch it, send it input, stop it, record and replay the
session, emit events, read the hosts and processes), it stops depending on
centurion-engine, and orchestration goes through Centurion. This ADR records
Centurion's side of that decision.

## Decision

1. **A Centurion capability runs agent command-line calls in a virtual
   terminal.** Centurion's headless Claude Code and Codex calls, and other
   agent command-line tools, run through a capability that starts the
   program in a virtual terminal, supervises it, and records the session.
   This ADR calls it the session capability.
2. **The capability is implemented in centurion.** ADR-0063 §2 and PRD R53
   hold: the capability is Centurion's, granted and called like any other
   ([ADR-0063](0063-effects-reach-the-world-through-granted-capabilities.md)).
3. **It links the impulsor library.** The terminal machinery (the virtual
   terminal, supervision, recording and events) is impulsor's, used as a
   library. centurion becomes a consumer of impulsor.
4. **impulsor is a library, not an orchestrator.** It no longer depends on
   centurion-engine. Multi-step scenarios that impulsor runs today as engine
   workflows become Centurion workflows; that move is impulsor's and
   Centurion's later work, not this ADR's.
5. **What does not change.** A headless call stays one model call, and no
   activity hands a whole task to a vendor's agent
   ([ADR-0062](0062-no-vendor-agent-activity.md)). The activity's Lua still
   builds the arguments, parses the output and extracts usage and cost
   ([ADR-0059](0059-model-calls-as-lua-activities-and-content-blocks.md),
   proposed).

## Not decided

Listed here so that nothing below is read as part of the decision:

- **How centurion pins impulsor:** a submodule like the engine, or a package.
  Until then centurion's one dependency set is the engine's
  ([engine.md](../engine.md)).
- **Input and approval prompts.** Whether a call may be sent input at all,
  under which grant, and whether that input may answer an approval or
  permission prompt (impulsor's
  [ADR-0002](https://github.com/locusipse/products/blob/main/impulsor/adrs/impulsor-0002-safety-rules.md)
  says it never answers one).
- **The effect log and replay.** How a recorded terminal session fits a
  capability call's effect-log row, the once default on a retry
  ([ADR-0064](0064-capability-call-retries-and-memoization.md)), and the
  replay substitute that answers calls from recordings.
- **The capability's shape:** its name, input, output and grant limits, and
  how it relates to `process.exec`, as one capability or two.
- **Proposed by the 2026-12-06 items, not decided:** structured output stays
  the main channel for a headless call, with the terminal adding supervision,
  input and a recording; the recording of a call is kept with the run; the
  session interface's shape, asciicast v3 as the recording format, replay by
  snapshot, and the event list.
- **Which platforms** the pseudo-terminal layer supports first.
- **Order:** whether the first Claude and Codex slice waits for the
  capability or ships on plain process execution and moves over later. That
  is a product question for the products repository.

[ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md)
(proposed) defines `process.exec` over pipes and replay from recorded calls.
It is to be revised by the ADR that settles the effect log, replay and input
points above. This ADR does not change ADR-0060's text.

## Alternatives considered

- **The runner inside impulsor, with impulsor running Centurion's calls.**
  Rejected by the owner: impulsor provides the terminal tooling, and
  orchestration goes through Centurion.
- **The runner as a component of its own, or in the engine.** Not chosen: the
  terminal machinery stays impulsor's library, and the capability over it is
  Centurion's, so ADR-0063 §2 needs no change.
- **Plain process execution only,** with the calls handed to whatever
  terminal the system has. Rejected on 2026-12-06: nothing would see a call
  that stalls or asks for input.

## Consequences

- centurion gains impulsor as a library dependency, outside its one
  dependency set until the pinning question is settled.
- The engine-boundary test is kept: the terminal machinery has nothing about
  models in it and lives in a library, not in Centurion's own code or in the
  engine.
- impulsor's tests and Centurion's real runs go through the same terminal
  code.
- The capability needs a further ADR before it is built: the open points
  above, and the revision of ADR-0060.

## References

- [spec.md](../spec.md#capabilities-and-grants),
  [architecture.md](../architecture.md#parts).
- [ADR-0059](0059-model-calls-as-lua-activities-and-content-blocks.md),
  [ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md),
  [ADR-0062](0062-no-vendor-agent-activity.md),
  [ADR-0063](0063-effects-reach-the-world-through-granted-capabilities.md),
  [ADR-0064](0064-capability-call-retries-and-memoization.md).
- impulsor: [architecture](https://github.com/locusipse/products/blob/main/impulsor/architecture/architecture.md),
  [ADRs](https://github.com/locusipse/products/blob/main/impulsor/adrs/README.md).
- Products (private): `impulsor/inbox/2026-12-06-impulsor-own-terminal-runner.md`,
  `centurion/inbox/2026-12-06-process-execution-through-impulsor.md`.
