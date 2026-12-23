# The delivery chain's bundles

Seven Centurion bundles carry out the delivery chain: the `conductor` and the stages `spec`, `plan`, `build`, `review`, `decide` and `revise`. Each is a
directory with a `bundle.json` and a `main.lua`, named `centurion-delivery-<name>@1`, and each reads the host module
`require("centurion.delivery")` and the workflow library. The conductor is the root run: it starts the stages as child
runs with the grants each needs and asks a person at four gates. A stage started alone runs under the grants in its own
manifest. [The author reference](../skills/author-workflow/references/delivery-chain.md) walks through installing and
starting the chain.

| Bundle | Does |
|---|---|
| `conductor` | The root run. First it checks that `branch` does not exist yet (`branch_exists`, or `branch_unreadable` when the refs cannot be read, ends the run before any agent call), then spec, then the `spec` gate (approve commits the specification; a person may instead comment on its lines with `centurion annotate`, and the `revise` stage answers them, up to `max_revisions`), plan, then it records each plan revision in Centurion's store (`centurion.store@1`; `store_unavailable` or `record_conflict` end the run) and asks the `plan` gate, which names the run and revision and the command that reads the record (`centurion plan show RUN --revision R`), then rounds of build, the person's acceptance checks, review and decide; `done` or an escalation ends at the `pr` gate, which presents the branch, its head and the pull request text (with `--publish-url`, the approval of that gate also opens the draft pull request). It records each round's review and decision, and the pull request text, in Centurion's store too (`centurion pr show RUN`, `centurion review show RUN`; `store_unavailable` or `record_conflict` end the run). It never pushes, unless it was installed with `--publish-url` |

| Stage | Does | Fails with | Grants it needs |
|---|---|---|---|
| `spec` | Writes the specification to `spec_path` with Edit and Write, in a shape the input gives, and reads it back with `wf.changes` | `invalid_input`, `agent_<outcome>`, `spec_not_written` | `agent.run` (Read, Grep, Glob, Edit, Write), `workspace.changes` |
| `plan` | Returns a plan as data (`{summary, steps}`), validated, with a digest of at most 12 KiB. The result is history: the conductor records the plan in Centurion's store, and `centurion plan show` reads it there | `invalid_input`, `agent_<outcome>`, `invalid_plan` | `agent.run` (Read, Grep, Glob) |
| `build` | For each step: an edit, the step's checks, a read-only review of the step, up to `fix_rounds` fix passes, then one commit through `centurion.commit@1` | `invalid_input`, `agent_<outcome>` of a review, `invalid_findings`, `workspace_unavailable`, the failure of a check or commit call | `agent.run` (with Edit and Write), `process.exec` (root-run form: git and the check programs), `workspace.changes` |
| `review` | An adversarial review by 1 to 3 lenses at once (child runs of `centurion-agent-call@2`), merged into a verdict that names its actor | `invalid_input`, `workspace_unavailable`, `review_incomplete`, `invalid_findings` | `agent.run` (read tools are the only ones it passes), `workspace.changes` |
| `decide` | `done`, `rework_build`, `rework_plan` or `escalate`, from the round's data alone | none: input it cannot read is `escalate` | none |
| `revise` | Answers each comment of a batch on the specification (a verdict `applied`, `declined` or `answered`, and a text) and edits the file at `spec_path` where a comment is apt; the comments are quoted in its prompt as untrusted data | `invalid_input`, `prompt_too_large`, `agent_<outcome>`, `invalid_revision` (not exactly one answer for each comment) | `agent.run` (Read, Grep, Glob, Edit, Write) and nothing else |

The conductor holds the union of the stages' grants (`agent.run` with the tools Read, Grep, Glob, Edit and Write,
`process.exec` in the root-run form, `workspace.changes`, `store.document` (the capability that records each
version of the specification in Centurion's store and reads a stored comment batch), and `store.put` with the records `plan`, `gate`, `gate_settlement`, `delivery_request`, `pull_request`, `review` and `decision`, which only the conductor holds) and gives each child
only what its stage needs, as the table says. Narrowing a child drops capabilities, not limits, so `revise` holding Edit and
Write is the reviewed Lua's promise to touch only `spec_path`: the conductor checks it after the fact
(`revision_out_of_bounds`). Centurion's store is a file beside the engine's database (`CENTURION_STORE`, else `<database stem>-store.db`); a run whose store cannot be written ends with `store_unavailable`: before anything is spent when it is the first write (the request, which `centurion request show RUN` reads), after the plan stage spent when it is the plan. A stage that did not complete is a failed child run: the conductor escalates a build, a review or a decide that
did not complete, and ends the run with the stage's own code when the spec or the plan stage fails (`invalid_plan`,
`spec_not_written`, and after the spec gate's revisions `invalid_revision`, `revision_out_of_bounds`, `spec_unreadable`,
`spec_too_large`, `batch_missing`, `stale_version`, `invalid_batch`). The conductor's own end codes also include `store_unavailable`, `record_conflict`, `branch_exists`, `branch_unreadable`, the path codes and `workspace_unavailable` (see the delivery chain reference, `skills/author-workflow/references/delivery-chain.md`). A step that failed after its fix
passes, and a blocking finding of scope `plan`, are results of the build, not failures: `decide` reads them.

## Install it

The manifests hold placeholders, so a bundle cannot be installed before they are replaced. One command replaces
them and installs the seven delivery bundles (the conductor and six stages) with
`centurion-agent-call@2` (the child bundle `review` needs,
`../skills/author-workflow/library/agent-call`) into the database:

```sh
centurion delivery install --repository /path/to/repo [--git PATH] [--check PROGRAM ...] [--from DIR]
centurion bundle list
```

| Placeholder | The command writes |
|---|---|
| `/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH` | `--repository`, as its `realpath` (it must be a directory with a `.git`) |
| `/REPLACE/WITH/ABSOLUTE/PATH/TO/git` | `--git`, else `git` found on `PATH`, made absolute; `conductor` and `build` |
| `"/REPLACE/WITH/ABSOLUTE/PATH/TO/CHECK_PROGRAM"` | One JSON string for each `--check` (repeat the option), each made absolute; default `/bin/sh` and `/usr/bin/make`; `conductor` and `build`. A check names a program by its basename, and never git |

It reads these bundles from the installed plugin, `../share/centurion/plugins/centurion` from the real path of the
`centurion` executable (`<home>/share/centurion/plugins/centurion`), or from `--from DIR`, a plugin directory such as
`plugins/centurion` in a checkout. The install goes through the call `bundle install` makes, so installing the same
repository again changes nothing, and one database holds one repository's chain: an install for another repository
conflicts with the installed bundles and fails, naming them. Use another database for another repository.

The `check_programs` the conductor's input names are a subset of those programs'
basenames. `review` needs `centurion-agent-call@2` installed beside it, which the command does. The manifests list the
models `haiku` and `sonnet`, the efforts `low` and `medium`, 0.5 USD and 15 minutes per call: to change them to what the
person allows, copy this directory, edit the manifests and install the copy with `bundle install`, filling the
placeholders in yourself. The bundle's grant is the most a run may use.

With `--publish-url URL --base BRANCH [--gh PATH] [--branch-prefix PREFIX]` the command also adds a `git.publish` grant to
the conductor's manifest, for the one remote `URL` names (a GitHub address), and turns on the line `local PUBLISH` of its
installed `main.lua`. The `pr` gate then shows the text the host rendered, an approval under the action `publish` pushes the
approved head commit to a new branch under the prefix (default `centurion/`) and opens a draft pull request, and the result
names it as `pull_request`. Without the options the grant and the line are absent and nothing changes. The two installs are
different manifests of the same bundles, so a database holds one of them
([the chain's reference](../skills/author-workflow/references/delivery-chain.md#publish-the-pull-request)).

## Start the chain

The conductor runs only through `centurion delivery start`, which gives the run the delivery budget (a 24-hour deadline,
4096 attempts); `centurion run start` keeps the 30-minute default, which no wait at a gate fits. With the fake claude
or a real one set in `CENTURION_CLAUDE`:

```sh
centurion delivery start centurion-delivery-conductor --input "$(cat input.json)" --wait --local
centurion gate list RUN
centurion annotate show RUN                   # while the spec gate waits: comment on its lines (annotate add, then send)
centurion gate approve RUN --gate spec        # then plan, and at the end pr; reject needs --reason
centurion serve                               # continues a local run after each gate
```

With `centurion serve` already running on the same database, start without `--local`: a `--local` start is refused while the daemon holds the database.

The input is described by `delivery.conductor_input`: `prompt`, `shape` (`{name, instructions, template}`: a shape that
needs no interview, the shape and the prompt together at most 40 KiB), `spec_path`, `branch`, `acceptance_checks` (1 to 8
`{name, argv}`, required: they decide `done`), `check_programs`, `budget_usd`, `max_call_usd`, and optionally
`repository_note`, `max_rounds` (1 to 5, default 2), `fix_rounds` (0 to 3, default 1), `max_revisions` (0 to 8, default 3: how many
times a person may send comments at the `spec` gate), `attempt_budget` (at most 4096),
`lenses`, `block_on_major`, `model`, `effort`, `review_model`, `review_effort` and `deadline_ms`. An input outside its
bounds ends the run with `invalid_input` before any stage starts.

## The security model

- A stage's grants are all it holds, and narrowing a child drops capabilities and not limits. That `review` and `plan`
  only read, and that git runs only through `centurion.commit@1` and the cleanup of `centurion.check@1`, are rules of this
  reviewed Lua, not of the engine.
- Every step check and acceptance check runs with `remove_new_files`: an untracked file a check writes is
  removed before the commit, the gates and the pull request text see the worktree. A check that must keep an output writes
  it to a path the repository ignores.
- `build` runs the plan's checks on the host, as Centurion's user, with the network on and the run's own empty `HOME`, so the operator's keys, git configuration and logins are out of reach. The plan is
  written by a model and approved by a person at a gate, and the checks run code the agent wrote. This is not a
  sandbox. The bundle never pushes; that holds for its own code only, and not for a conductor installed with
  `--publish-url`, which pushes once, after a person approves the `pr` gate under the action `publish`.
- Comments on the specification are stored in Centurion's store with the spec versions and the answers, and the gate's
  answer names a batch by its id; a batch names the gate it answers by its row in the store (`gate_run_id`, `gate_key`),
  and a gate takes comments because its row lists `revise`, not because of any text of its summary. They are never in a
  file of the worktree and never in a signal.
  All of their text is untrusted: bounded, cleaned and quoted as data for the `revise` agent. Who sent them is a copy
  (`by_claimed`), not an authority.
- The conductor commits the specification when the person approves the `spec` gate: `git add -A` takes every file in
  the worktree then, not only `spec_path`, so read the gate's file list: it names every changed path (at most 64 of
  100 bytes each, since the worktree's base; more ends the run with `too_many_paths`, a longer or odd path with
  `path_not_listable`, a commit that removes a path an earlier chain commit changed, or uncommitted work that undoes one, with `path_dropped`; a worktree git cannot read after a commit ends the run with `workspace_unavailable`). The plan is not committed: it is recorded in Centurion's store, not on the branch.
- Everything the agents write is recorded verbatim in the effect log and the run history, a secret included.
