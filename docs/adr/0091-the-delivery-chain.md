# 0091 — The delivery chain: conductor, stage workflows and their host contracts

- Status: proposed
- Date: 2026-12-09
- Author: Claude Code agent, workspace delivery chain piece e
- Accepted-by: pending
- Accepted-on: pending
- Ratification: pending

## Context

Delivery chain piece e
([PRD R65 to R68](https://github.com/locusipse/products/blob/main/centurion/prd.md#delivery-chain))
is the conductor and the spec, plan, build, review and decide workflows, as
Centurion bundles over pieces a to d: the agent activity
([ADR-0085](0085-the-agent-activity.md)), the check activity and
`process.exec` ([ADR-0087](0087-check-activity-and-process-exec-contract.md)),
the workflow library ([ADR-0088](0088-the-workflow-library.md)) and gates,
steering and the workspace snapshot
([ADR-0089](0089-gates-steering-and-the-workspace-snapshot.md)).

No engine change is needed. What the pieces leave open, and this ADR decides:

1. `process.exec` takes its worktree from the grant, and the agent activity
   makes the worktree per root run. A check cannot run in the worktree the
   agent edited. ADR-0087 left the grant form for that to a later ADR.
2. A delivery run waits at gates for hours. The default run budget (ADR-0085
   section 3: a 30-minute deadline, 16 attempts, 1 MiB) cannot hold it.
3. The build must commit each step, once, and never fetch or push.
4. The plan, the findings and the verdict are data that decides what happens
   next, so they need schemas and a validator that fails closed.

Sections 2 to 7 describe what steps e2 to e5 build and are updated as each
lands. Section 1 is built; sections 2 and 3 are built with step e2, and
sections 4 and 5 with steps e3 and e4. Each step changes this ADR in the
commit that changes the code.

## Decision

### 1. The root-run worktree grant for `process.exec`

The `worktree` limit of a `process.exec` grant takes exactly one of two forms.

- **The string form**, unchanged: an absolute path to an existing directory
  (ADR-0087 section 2).
- **The object form**: `{"root_run": true, "repository": "/abs/repo"}`. Its keys
  are closed. `root_run` must be `true` (`false`, a string or a missing key is
  refused) and `repository` is required. The repository is checked as the
  `agent.run` grant checks its own: an absolute, normalized path that is its
  own `realpath` and holds a `.git`. It is checked when the grant is parsed,
  at root start and on every call, as every `process.exec` limit is.

The two forms are exclusive: a grant has one `worktree` member, and the engine's
JSON keeps the last of a repeated key, so a grant cannot give both. An object
with a string path inside it, or a string form that carries the object's
members, fails on the unknown key. The earlier text that called the object form
reserved and refused in version 1 is gone.

**The worktree is resolved on every call.** The agent activity makes the root
run's worktree on its first call, so no path exists when the root starts. For
each call the capability asks the host for the path of the calling root run
(`agent_run::worktree_path(context.root_run_id_)`, from the same settings that
`agent.run` and `workspace.changes` use, so the three name one directory), then
checks it:

1. Nothing at the path is `worktree_missing`, as is a runtime that cannot name
   a path. This is the case before the run's first agent call.
2. The path must be a real directory, not a symlink and not a filesystem root,
   or the call is `worktree_mismatch`. The path is canonicalised.
3. `.git` must be a regular file that says `gitdir: <admin directory>`. The admin
   directory's `gitdir` file must point back at this `.git`, and its `commondir`
   must resolve to the git common directory of the grant's repository. Otherwise
   the call is `worktree_mismatch`.

`agent.run` and `workspace.changes` check the same fact by asking git
(`rev-parse --git-common-dir`). `process.exec` reads the three small files
instead, so that the capability starts no program of its own before the
command, and so that a test can lay a worktree out without git. A `.git` file
rewritten to another repository's admin directory, to another work tree's, or to
a directory that is no work tree, fails the comparison.

Neither failure is retryable. A call's `cwd` is then checked inside the
canonical worktree exactly as for a static one. Between the check and the
`fchdir` there is a window in which the directory can be swapped; it is the
accepted race of ADR-0087 section 2 and `process.exec` stays "not a sandbox".

**Where it is wired.** `exec::options::worktree_for_root_run_` carries the
resolver. `centurion::host::worktree_resolver(agent_run::options)` builds it,
`centurion::process::install` takes it, and `main.cpp` passes both the same
`agent_run::options`, so the one set of options serves every command that
evaluates runs: a local start, `serve` and the in-process continuation of a run
after a gate. A runtime built without a resolver refuses every call of such a
grant with `worktree_missing`.

The start-time policy checks the object form's keys and the repository and does
not look for a worktree, which does not exist yet. The static path checks apply
to the string form only. The capability's limits schema digest is unchanged: the
object form only adds a value that version 1 used to refuse.

### 2. The delivery start and its budget

Planned (step e2). Centurion adds its own start command, `centurion delivery
start <bundle> --input JSON [--key K] [--wait] [--local]`. It uses the existing
per-start budget: `bundle_start.budget_` in-process and the `budget` argument of
`run.start_bundle` through a daemon. It needs no engine change and leaves the
default runtime budget alone. The profile: run deadline 24 hours; attempt
ceiling 4096; input and result budgets 16 MiB each; evidence 16 MiB; effect log
256 MiB; concurrency 4. Other bundles keep the ADR-0085 defaults.

### 3. `centurion.commit@1`

Planned (step e2). A Lua activity over `process.exec`. Its input is
`{message, step_key, branch?}`, never argv. Every git call runs with
`-c core.hooksPath=/dev/null -c core.fsmonitor=false -c user.name=Centurion
-c user.email=<fixed>` and without `-s`. The steps: look up the step trailer;
switch to the branch with `git switch -c`, which counts as done when HEAD is
already that branch; `add -A`, again; `commit -F - --trailer
Centurion-Step=<root>/<key>` as a `once` call, which parks when the outcome is
unclear ([engine ADR-0031](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0031-lua-activities-over-capabilities.md)).
It never fetches or pushes. The branch lands in the shared repository's refs,
through the worktree's common git directory.

### 4. The host module `centurion.delivery`

Planned (step e3). The schemas for the plan, the findings and the verdict (the
verdict names its actor), fail-closed validators, a bounded `render_plan`,
`worst_case_attempts`, and a pure `decide` that returns `done`, `rework_build`,
`rework_plan` or `escalate`.

### 5. The contracts of the stages and the conductor

Planned (steps e3 and e4). Spec, plan, build, review and decide are child
bundles; the conductor is the root run. The gates are `spec`, `plan` (again after
every re-plan), `escalate` and `pr`. The workflow never pushes: its last gate
presents the branch and a PR body, and a person pushes.

### 6. Bounds and the security model

- Narrowing a child's grants drops capabilities but not limits ([engine ADR-0030](https://github.com/locusipse/centurion-engine/blob/master/docs/adr/0030-capabilities-and-grants-on-the-run.md)).
  A read-only review and git only through `centurion.commit@1` are rules of
  reviewed Lua, not of the engine.
- Checks run code the agent wrote, on the host, as Centurion's user, with the
  network on. This is not a sandbox. "Never pushes" holds for the workflow's own
  code only.
- The root-run grant does not widen what a command can reach: it replaces a
  path the bundle author typed with a path the host derived and checked.
- Anything an agent writes, a secret included, is recorded verbatim by
  `workspace.changes` and in agent output (ADR-0089).

### 7. Facts from the first dogfood run

Pending (step e5).

## Alternatives considered

- **A `{"per_run": true}` object with no repository.** Nothing would tie the
  worktree to the repository the bundle's author reviewed, so a path planted at
  the worktree location would run commands. The repository key and the
  common-directory comparison close that.
- **Run `git rev-parse` in the capability.** It is what the other two
  capabilities do. It needs a git path in the options, a second child process
  per call and a scrubbed environment. Reading three small files gives the same
  comparison and keeps `process.exec`'s only child the granted command.
- **Create the worktree from `process.exec`.** The agent activity owns the
  worktree's life under a lock beside it. A second creator would race it.
- **Let the string form carry `{run}` placeholders.** A path built from text is
  a second way to name a directory. The closed object has one meaning.

## Consequences

- A bundle can run `centurion.check@1` in the worktree its agent edited, in every
  runtime that evaluates runs, and a replayed run finds the same directory.
- A check before the run's first agent call fails `worktree_missing`; a bundle
  that wants to check first makes the worktree with an agent call.
- A repository whose worktrees are laid out differently from `git worktree add`
  (for example with relative paths in the `.git` file, which are resolved against
  the work tree) is accepted when the files agree; a layout git adds later may be
  refused until the comparison is extended.
- The first call of the grant reads three files under the repository's `.git`.

## Open points

For the owner to decide before this ADR is accepted:

1. The per-start profile values of section 2.
2. Whether a `major` finding blocks (default: only `blocking`).
3. Whether the spec and the plan are committed to the branch.
4. The DCO sign-off: the chain commits without `-s` (section 3).
5. `HOME` for checks: the host's, or a scratch one.
6. Whether a session may approve gates during the dogfood run.
