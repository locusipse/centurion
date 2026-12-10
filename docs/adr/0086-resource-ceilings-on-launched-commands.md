# 0086 — Resource ceilings on launched commands

- Status: accepted
- Date: 2026-12-08
- Author: Claude, at the owner's request
- Accepted-by: the owner
- Accepted-on: 2026-12-10
- Ratification: independent
- Ratification-evidence: the owner's instruction of 2026-12-10 to accept it, after [Centurion PR #82](https://github.com/locusipse/centurion/pull/82) proposed it

## Context

[ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md)
lets a run start a granted command in its worktree. The command gets a
deadline, its own process group and a ceiling on output. It gets no ceiling
on CPU or memory.

The command runs on the same machine as the daemon, Explorer and every
other run. The engine bounds its own Lua: one workflow evaluation has 4 MiB
and about a million instructions, and one Lua activity attempt has 64 MiB
and 100 million instructions
([engine spec, Limits](https://github.com/locusipse/centurion-engine/blob/main/docs/spec.md#limits)).
Nothing bounds a build, a test suite or a media tool that the run launches.

So a command that goes wrong cannot crash the daemon directly, and can
still take the machine from it:

- A command that uses every core slows the daemon, its clients and every
  other run until its deadline.
- A command that uses all the memory can make the operating system kill
  another process, and the daemon is a candidate.

A run survives the daemon being killed
([engine spec](https://github.com/locusipse/centurion-engine/blob/main/docs/spec.md#what-the-engine-is)),
so the damage is lost time and parked calls, not lost work. It is still a
failure one bad command should not be able to cause.

ADR-0060 is accepted and is not edited. This ADR adds to it.

## Decision

1. **A `process.exec` grant carries resource ceilings:** memory, CPU, and
   the number of processes the command may have alive at once.
2. **No grant is unlimited.** A grant that names no ceiling gets the
   daemon's configured default. The daemon's configuration also sets the
   highest ceiling any grant may ask for; a bundle asking for more is
   refused when it is admitted.
3. **The operating system enforces a ceiling where it can.** On Linux the
   command runs in a control group of its own with memory, CPU and process
   limits. The limits cover the whole process tree, whatever the command
   starts.
4. **Where the operating system cannot, the supervisor watches.** macOS has
   no control groups. There the supervisor samples the process group's
   memory and CPU and ends the command when it is over a ceiling. This is
   best effort: a command can overshoot between samples, and the ADR says
   so wherever the ceiling is documented.
5. **Launched commands yield to the daemon.** A command starts at a lower
   scheduling priority than the daemon on every platform.
6. **Going over a ceiling has its own outcome.** The call ends as
   `resource_exceeded`, naming the ceiling, and the effect log records it.
   It is distinct from a failed exit and from a deadline. The activity
   decides whether to try again; the capability does not.
7. **Every call records what it used:** peak memory and CPU time, with the
   call's record. A ceiling is then set from measurements, and the numbers
   are available to telemetry.
8. **Heavy commands are limited in number as well as size.** An activity
   that launches builds or tests has its own concurrency limit, through the
   engine's per-type limits
   ([engine ADR-0017](https://github.com/locusipse/centurion-engine/blob/main/docs/adr/0017-claim-only-what-a-lane-can-take.md)).
   The default is one at a time per machine.

*To verify while building:* how a control group is created without root on
the hosts in use (a delegated subtree, or a transient scope from the
service manager); which per-process limits macOS actually enforces; and how
often the supervisor must sample to keep the overshoot small.

## Not decided here

- **The session capability.** An agent session can start builds too, and
  has the same exposure. Its ceilings belong with `session.run`
  ([ADR-0073](0073-bounded-impulsor-session-calls.md)) and should use the
  same mechanism.
- **Running commands on another machine.** Moving heavy work off the
  daemon's machine is the stronger answer, and is a hosting decision.
- **Containment.** A ceiling limits how much a command uses, not what it
  may touch. That is ADR-0040's.

## Alternatives rejected

- **The deadline alone.** It bounds how long the harm lasts, not the harm.
  Thirty minutes of a starved daemon is still a starved daemon.
- **Lower priority alone.** It helps with CPU and does nothing for memory.
- **A container for every command now.** It would give both ceilings and
  containment, and brings an image, a runtime and file-sharing rules for
  the worktree. That is ADR-0040's size of change; ceilings are needed
  before it.
- **Trusting the grant review.** A reviewer can check which program runs,
  not how much memory a test suite will use on a bad day.

## Consequences

- A bad command ends by itself, with a clear reason, without taking the
  daemon with it on Linux, and usually on macOS.
- Grants get three more fields, and bundle validation checks them against
  the daemon's ceiling.
- The owner's development machine is macOS, where enforcement is best
  effort. The strong guarantee needs a Linux host.
- Builds that legitimately need most of the machine need a grant that says
  so, and run one at a time.
- The spec's description of grants, and the authoring skill's reference,
  change with the code ([ADR-0066](0066-where-lua-files-and-the-authoring-skills-live.md)).

## References

- ADR-0060, ADR-0063, ADR-0064, ADR-0073, ADR-0040.
- centurion-engine: [spec, Limits](https://github.com/locusipse/centurion-engine/blob/main/docs/spec.md#limits),
  ADR-0017, ADR-0030.
