# Centurion's store

Centurion keeps what it records about its runs (a run's plan, gates and
records, each finished model call, an eval's cases and summary) in a SQLite file of its own,
beside the engine's database: `$CENTURION_STORE` when that is set, otherwise
`<database stem>-store.db` (`centurion-store.db` for the default `<home>/data/centurion.db`, where the home is
`$CENTURION_HOME`, else `~/.centurion`).
The file is created with mode 0600 on the first write, under its own version
table, `_centurion_migrations`. A writer migrates it, except a command while a
daemon serves the database (it asks you to restart `centurion serve`); a reader
migrates nothing and refuses a store a newer Centurion wrote. The store records
which engine database it belongs to and refuses a writer for another one; after
both were moved, [`db rejoin`](copy-and-restore.md#after-a-move-or-a-copy) sets it. A
database of `:memory:` has no store unless `CENTURION_STORE` names one. Back up
both files together: [`centurion db backup`](copy-and-restore.md) does. The `centurion.store@1` activity, over the `store.put`
capability, writes a plan, a gate, a gate's outcome, a delivery record (request, pull
request, review, decision) or an eval's case and summary (`eval_case`,
`eval_summary`, written by `centurion eval`) to it; a bundle that calls it declares
`{"capability": "store.put", "limits": {"records": ["plan", "gate",
"gate_settlement"]}}`, naming the kinds it writes. The `centurion.store-read@1` activity, over `store.read`,
reads what the CLI recorded for the run (a gate's answers, steering notes) and a
run tree's model-call total (`model_calls`, which `centurion eval` reads to hold
its spend ceiling); its
grant is `{"capability": "store.read", "limits": {"records": ["gate_answer",
"steering_note"]}}`.
The `centurion.store-document@1` activity, over `store.document`, records each spec
version (and the answers to a comment batch) in the same store and reads the
batches `centurion annotate send` wrote there.
`centurion pr show RUN [--writer W] [--json]`, `centurion review show RUN [--writer W]
[--round N] [--json]` and `centurion request show RUN [--writer W] [--json]` print what a run
recorded (the pull request text, each round's review with its findings and its decision, and the
request that started the run with its limits; `centurion.pull_request.v1`,
`centurion.review.v1` and `centurion.delivery_request.v1`) from the store alone.
`centurion plan show RUN [--revision N] [--json]` prints a recorded revision from
the store alone, with no daemon and no engine database; `--json` is the
`centurion.plan.v1` contract (exit 1: nothing recorded or no store configured; 2:
store written by a newer Centurion). `centurion run metrics RUN [--json]` reports what a run's model turns and agent
calls came to, from the `model_calls` rows that each finished call writes to the
store: by vendor and model, the calls, their outcomes, tokens, cost (with the
number of unpriced calls, such as every Codex call) and p50 and p95 latency, and
the replayed calls, counted apart and never in the cost. `--json` is
`centurion.run_metrics.v1`. It reads the store without migrating it, only for the
root run's owner, and takes the root run's identifier. A run made before the
store kept model calls has none, and the command says so; it never reads them
back from the run's history. A reader that finds no store, or one from before
the table, exits 0 with that message; on a database whose engine schema is
behind, such as one of 0.4.0 before `db migrate`, it refuses with
`older_database`, as other reading commands do. A replayed turn writes the same
row with implementation `replay`: the recorded usage and cost are kept, and the sums
count it under `replayed_calls` only.

A `delivery start` that chooses models or an earlier run to resume from writes a
`start_choices` row before the run starts, under the start's principal and request
key; the run's admission names the same key. `call_states` names, for each shared
agent call that completed, the commit that holds its worktree's state and the
store that keeps it. `resume_notes` says per call why nothing answered it, keeps the place of
each miss so another process continues the same prefix, and marks a state a
parallel sibling may have touched (`mixed_state`); `centurion run metrics`
lists them. A reused call also gets a `call_states` row for the resumed run, with `source_run_id` and
`source_activity_id` naming the call of the earlier run that answered it (both null for a state the run made
itself). A `workspace.take` call writes a `call_states` row too: the worktree after the merge. A reused call
is a `model_calls` row with implementation `reuse`, cost 0 and the run and
activity it was taken from.

## Actors, gates and who answered

An actor is a person (mapped from a principal), a workflow (mapped from a bundle)
or a delegated actor: a person who `acts_for` another's principal and may hold
`question.answer` only. `centurion actor list`, `add`, `grant` and `revoke`
manage them. `question.answer` is also given to every person who held
`gate.answer` when the store was migrated.

A gate is an approval or a question. A gate whose answers start with `answer`
and offer no decision is a question; every other gate, including every gate
recorded before there were two kinds, is an approval, which a delegated
actor never answers. Each action record names the actor, the principal, the
grant and the route the request took (`daemon`, `local` or `workflow`), and
`centurion gate list RUN --json` carries the gate's `kind` and, on its
settlement, the `actor` and `source`. The [run contract](../run-contract.md) is
what another program may rely on.
