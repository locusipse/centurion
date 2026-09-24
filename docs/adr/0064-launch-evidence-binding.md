# 0064 — The supervisor owns the launch ordering; the caller owns the publishing

- Status: accepted
- Date: 2026-09-24
- Author: Claude Code agent, Centurion task 6584
- Accepted-by: Claude Code agent, Centurion task 6584
- Accepted-on: 2026-09-24
- Ratification: self

## Context

ADR-0045/0046 give recovery its only negative knowledge: with no admitted
`intent` for an attempt, the effect provably never started. That guarantee is
an ORDERING — the intent must commit before the effect begins — and an ordering
is only as good as the code that observes it.

For a supervised command the effect begins at `fork`. So the ordering has to be
enforced inside the supervisor, at the one place that knows when a child comes
into existence.

But publishing evidence needs `centurion.store`, and `centurion.exec` is a leaf
that must not depend on it to run a process. Making the supervisor call an
`evidence_publisher` directly would invert the dependency graph for the sake of
one call.

## Decision

### The supervisor owns the order; the caller owns what happens at each point

`launch_observer` gives `run` three hooks — before the fork, immediately after
it, and after the reap. The supervisor decides WHEN they fire; the caller
decides what they do, which in practice is `publish_intent`,
`publish_process_start` and `publish_evidence` on the branch's
`evidence_publisher`.

The sequence is therefore a property of this supervisor rather than of whoever
calls it, and `centurion.exec` still depends on nothing but libuv and the
standard library.

### A refused intent aborts the launch

When `before_spawn` reports an error, nothing is spawned and the result is
`invalid_request` — not `spawn_failed`, because nothing was spawned. A
supervisor that ran the command anyway would put an effect in the world that no
record claims, destroying exactly the negative knowledge ADR-0045 built.

### The identity hook fires immediately after the fork

Attesting a process start reads a marker that exists only while the process
does. The hook therefore runs before the pipes are adopted and before any other
parent-side work that could fail or block. Moving it later is not a style
question: a short-lived child would be gone, and the checkpoint would degrade
to unattested for no reason but our own sequencing.

A failure in this hook does NOT abort. The child is already running, and
refusing to acknowledge a process that exists is the one outcome worse than an
unattested checkpoint.

### An unstartable command reports no outcome

When the child forks and then fails to `execve`, `after_spawn` has already
fired — a process really was started, it simply never became the command — and
`after_exit` does not. The operation is left for reconciliation rather than
closed with a result nobody observed.

Synthesizing an outcome was rejected. The child does exit 127, so a plausible
`exited(127)` was available; recording it would have erased the distinction
between "the tool said no" and "we could not run the tool" that ADR-0058 keeps.

### The hooks are optional

A default-constructed observer makes `run` behave exactly as the
single-argument overload, so a caller that wants no evidence does not take a
different code path through a security primitive.

## Consequences

- `command.exec` (task 6703) can bind durable evidence to a real process
  without the supervisor knowing the store exists.
- The orderings are enforced by tests that watch the filesystem and the process
  table rather than a call counter: whether the command's marker file exists at
  the moment intent is published, and whether the pid handed over is alive when
  the hook runs.
- What this does not do: publish anything itself. The supervisor has no
  evidence vocabulary, and the content of every record stays with the caller
  that owns the contract it is describing.
