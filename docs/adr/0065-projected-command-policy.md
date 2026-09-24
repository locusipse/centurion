# 0065 — A command records the policy revision it was admitted against

- Status: accepted
- Date: 2026-09-24
- Author: Claude Code agent, Centurion task 5793
- Accepted-by: Claude Code agent, Centurion task 5793
- Accepted-on: 2026-09-24
- Ratification: self

## Context

Migration 0029 recorded `policy_entry_name` and `policy_digest` on every
command execution with nothing behind them, noting that the reference would
arrive with this task. Until it did, an execution could name any policy at all,
and nothing could answer what that policy actually said.

The question an audit asks is not "what does the policy allow" — that is
readable from the current configuration — but "what did it allow WHEN this
command ran". A configuration file cannot answer that, because it has since
been edited.

## Decision

### A row is one immutable revision, identified by its content

`command_policies` holds one row per revision of one entry. The digest of the
frozen content is the identity; the `revision` number is for humans, so an
operator can say "revision 3" without quoting a digest.

A revision is immutable, enforced by trigger. Editing one in place would
rewrite the rules that past executions were admitted under, which is the single
thing this table exists to prevent.

### Re-projecting an unchanged policy recovers its row

A daemon restarting with unchanged configuration must not invent a revision, or
the number would count restarts rather than changes. Content decides identity,
so an unchanged projection returns the existing row and reports that it was a
repeat. A changed policy under the same name becomes a new revision, and
executions keep pointing at the one they ran under.

The revision number is assigned by the store rather than by the caller: it is
the next one for that entry, and a caller choosing it could reuse or skip.

### The reference is a trigger, because SQLite cannot add a foreign key

`ALTER TABLE` cannot add a `REFERENCES` clause to a table that already exists,
and `command_executions` was created in 0029. Rebuilding that table to attach a
real foreign key would rewrite a table this branch has already shipped
migrations for; a trigger gives the same guarantee with none of that.

Two triggers carry it. One refuses an execution naming a revision nobody
projected. The other refuses to delete a revision that executions point at,
because the rules an execution ran under must stay readable for as long as the
execution does.

### This tightens an existing contract, deliberately

Every execution now needs a projected policy, and the tests that insert
executions had to project one. That is the constraint doing its job: before
this, a test — and a caller — could name a policy that never existed.

## Consequences

- An audit can read the exact rules a command was admitted under, from the
  database alone, however the configuration has changed since.
- A daemon must project its validated policy at startup before running
  anything, which is the ordering the acceptance criteria asked for and is now
  enforced rather than assumed.
- The `revision` column gives operators a stable way to refer to a policy state
  without digests, while identity stays content-addressed so the two can never
  disagree about which revision is which.
