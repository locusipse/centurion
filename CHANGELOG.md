# Changelog

What changed in each tagged release of this repository, newest first.

## Unreleased

- A command that starts, answers, moves or pauses runs in its own process (`--local`, `--daemon never`) refuses, as a
  daemon does, where the store belongs to another database, was written by a newer Centurion or cannot be read. Before,
  it carried out every due run of a moved or copied database. Commands that only read and `run cancel` go on. See
  [docs/guides/copy-and-restore.md](docs/guides/copy-and-restore.md#after-a-move-or-a-copy).
- `centurion db rejoin` makes the store belong to its database again after both were moved or copied, so that a daemon
  starts. It refuses while a run could go on in both places, and `--check` lists every unfinished run and changes
  nothing. `store_mismatch` names it. See
  [docs/guides/copy-and-restore.md](docs/guides/copy-and-restore.md#after-a-move-or-a-copy).
- After a machine slept, or a process was stopped, for longer than a lease, `centuriond` goes on: the attempt is
  dropped and recovered instead of ending the scheduler behind a daemon that looked alive. An attempt that was told to
  stop starts no further capability call. A daemon whose scheduler ends on an error says so and exits.
- A project's own commands can run as workflow steps. A `process.exec` grant may name a script of the folder a command
  runs in, as `<label>:./<path>`; the file is looked up at every call. A call may say how many bytes of each output to
  keep (`output_bytes`) and that it wants the end (`output_keep = "end"`). A call with
  `hold_folder = true` holds a shared lock on its folder while the command runs, so that another program can tell whether
  one still works there, and a step tried again after a crash waits for a command that survived. `workflow check` prints
  the refusal of an earlier manifest as lines. See
  [docs/guides/grants.md](docs/guides/grants.md#scripts-of-the-folder).
- `workflow check` says whether an update has to ask a person, and with which words: `asks` and `say`, by what
  changed since the version that used the database last. The text output ends with the same lines. The store's record
  of versions now keeps the order of use. See [docs/guides/tool-changes.md](docs/guides/tool-changes.md#ask-before-an-update).
- A bundle may bring the Lua of its own steps (`activities`, engine `lua-5.5-v15`). For now such a step may not call
  `agent.run`, `turn.call` or `git.publish`. `workflow rehearse` runs a step that calls no capability and answers the
  others; `script check` of a step's file only parses it. See
  [docs/guides/bundle-manifest.md](docs/guides/bundle-manifest.md#a-step-of-the-bundles-own).
- A start's input may give the whole list of programs of a `process.exec` grant, each approved as a written one is.
  Any other blank stands only for a program or a folder that the approval question names; an install refuses it
  elsewhere, and so does the start of a bundle installed before.
  A blank is also refused where its value could be approved for another place of the manifest.
- `centurion db backup` backs up the database and Centurion's store beside the database, and `centurion db restore` puts
  a backup back after setting aside what stands, asking first when it is of another version. A backup removes the older ones it
  certainly replaces and keeps the newest of each of the last two versions; what was set aside stays. Commands that write the
  database write their version into the store first; a command that only reads refuses a database whose engine schema is behind
  (`older_database`). While a restore is unfinished, the commands that open the database
  refuse. See [docs/guides/copy-and-restore.md](docs/guides/copy-and-restore.md).
- `centurion workflow changes` lists what changed in the tools a workflow can use, and `centurion workflow check
  <folder>... | --configured` reads workflows against that list and says of each: fine, must change before a version,
  could use something new, or cannot tell. It runs no workflow, and also says what `bundle install` or a start would refuse. With `--installed` it also reads the bundles
  the database holds, those of an earlier release too, names the runs that wait on them, and neither writes nor migrates
  the database. Exit status 0 does not mean fine: a workflow it cannot tell about leaves it 0. A tool that goes after 0.5.0 is announced one release before. See
  [docs/guides/tool-changes.md](docs/guides/tool-changes.md).
- The plugin has a skill, `update-workflow`, and an agent, `workflow-updater`, that adapt existing workflows when
  Centurion's tools change: they change a copy, show the difference and any new permission, and leave accepting it to
  you.
- **Breaking:** a run whose bundle needs a folder or program waits at its start until a person approves it, unless
  `config.toml` lists it for that workflow. An approval holds for one workflow in exactly the form it had, with those
  it starts: changed, it asks again. `centurion gate approve` asks for a typed `yes` at a terminal; `centurion grant
  list` and `grant remove` show and take back approvals. `centurion eval` allows what `--allow-folder` and
  `--allow-program` name, for that command only, and asks about the rest. The programs that an agent grant's command
  prefixes name are asked about too. A start that needs a folder or program is refused when a listed child is not
  installed, or when a bundle with Lua modules was installed before digests were kept: install it under a new version.
  Stop an older daemon after updating. See [docs/guides/grants.md](docs/guides/grants.md).
- `centurion workflow digest <folder>` prints the digests approvals are held by, and `centurion grant carry --from
  <folder> --to <folder>` gives the approvals of one folder's workflows to the listed folder's next form, each
  workflow by itself, and names those it cannot carry.
- `bundle install` and `workflow install` say when an installed version keeps a copy of Centurion's modules that
  differs from the present one.
- Under `--daemon join`, a command sends nothing to a daemon that serves another database schema: it says to stop it.
  A `centurion` 0.4.0 command under `--daemon join` beside a new daemon still creates its run, and prints a migration
  error. The start of a bundle that needs something unlisted is held for a typed yes; a script run, or a bundle whose
  needs are all listed, starts. Update the command with the daemon.
- **Breaking:** a bundle's manifest has one new form, `"schema_version": 2`, which adds `purpose`, `requires`,
  `output_contract`, `options`, `steps`, `gates`, `children`, `effects` and `slots`, and calls `grants` `needs`. A bundle
  of the earlier form is refused when it is installed or started; `centurion workflow convert <folder>` rewrites it. A run
  open before the update goes on. A result must now be a JSON object. See
  [docs/guides/bundle-manifest.md](docs/guides/bundle-manifest.md).
- `centurion workflow rehearse <folder>` walks the cases of a bundle's `rehearsal.json` with no model and no program, and
  fails on a step, gate or child that the manifest does not list, on a step or gate of another kind, on anything an
  install would refuse, on a case that does not end, on a scripted answer no call took, and on a failed case that ends
  with another `code` than it gives.
- A start by a prefixed name is refused when a child the workflow lists cannot be installed.
- The library child bundles are `centurion-agent-call@4`, `@5` and `@6` (were 1, 2 and 3), and the examples have a new
  version each. `wf.parallel` calls `@5` and `@6`, so install them.
- `wf.finish`'s `logs` and `wf.refusals()` are lists when they are empty.
- A step's `kind` is `exec`, `model`, `activity`, `gate` or `child`, and `*` in a step's id matches any characters. A
  translated bundle lists the steps its script can take.
- Every shipped bundle has a full manifest and a `rehearsal.json`. A `rehearsal.json` may name, in `holds`, what a
  parent would hold for a bundle that runs as its child. The review example no longer fails when there is nothing to
  verify, and the author-workflow skill writes the new form and rehearses it.

## v0.4.0 (2026-12-28)

- The Centurion plugin for Claude Code and Codex is version 0.2.0.
- **Pools: a limit on how much heavy work runs at once on a machine.** `[pools]`
  in `config.toml` names them, and `heavy` has one slot unless it says otherwise.
  A workflow's activity call states `uses = { heavy = 1 }` and its bundle's
  manifest `pools` (surface `lua-5.5-v12`); `centurion pool run -- <command>`
  holds a slot for a command line outside any run, and `centurion pool list`
  shows who holds and who waits. See
  [docs/guides/pools.md](docs/guides/pools.md).
- The `centurion` program is smaller. Its symbol names held the whole command
  tree, help text included, once for every function that used it; with
  etcli-cpp v0.3.0 they only name the tree. Commands behave as before.
- On macOS, `cmake --install` puts LLVM's licence in `share/centurion/licenses/llvm/`, for the LLVM runtime a release
  ships beside the programs.
- `cmake --install` puts the notice of RE2's `util/rune.cc` in `share/centurion/licenses/re2/NOTICE`; RE2's licence
  file does not hold it.
- **Breaking:** the delivery chain is removed: its conductor and six stage bundles, `centurion delivery install` and its
  options (the command is now unknown, exit 2), the Lua module `centurion.delivery` and the authoring skill's reference for
  the chain. A bundle that requires `centurion.delivery` and is installed from now on still installs, and its runs fail
  with `lua_runtime_error`, `Lua workflow evaluation failed`, which does not name the module.
  `delivery.validate_batch` is now `wf.validate_batch` in `centurion.workflow`, with the same behaviour; the module's other
  functions are gone. A database keeps each installed bundle with the module sources it was installed with.
  **A chain installed by v0.3.0 or earlier no longer runs. Finish or cancel its waiting runs before the update.** Its
  grants pass `HOME` to commands, which `process.exec` now refuses (see the `HOME` entry below): a new run is refused with
  `process.exec: HOME is the run's own; remove it from env.pass`, and a waiting run goes on until it next runs a command.
  One waiting at its plan gate pays for one more agent call when approved and then fails with `invalid_grant`.
  `centurion delivery start` and its 24-hour budget, `centurion.commit@1`, the root-run
  worktree grant, `git.publish` and `centurion.publish@1`, comments on a document, every table and record of Centurion's
  store, and `plan show`, `request show`, `review show` and `pr show` stay.
- A model turn with tools on Claude Code or Codex now lists each tool with its description in the system text and says
  it is asked for in the reply. The description never reached the model before, and the read-and-answer example could
  call `read_file` as a tool of its own, read nothing and not answer.
- The diff-summary example checks in the workflow that the summary's file list names every changed file, sends it back at
  most twice with the missing names, and then fails `files_not_named`. It takes a diff as `git diff` writes it.
- Two kinds of gate. `wf.gate` is an approval, which only a person answers; `wf.ask` is a question, which a person or a
  delegated actor (`centurion actor add person NAME --for-principal P --acts-for local`, granted `question.answer`)
  answers, with `centurion gate answer`. Migration `0020_gate_kinds` adds the grant and records the route of each action.
  A second answer and an answer to an ended run are `conflict` with `details.reason` `already_answered` and `run_ended`.
- `centurion.run.get` reads a run's state, step, outputs and pending gates in one request. What another program may rely on
  is written down in [the run contract](docs/run-contract.md).
- Workflow folders: each `[workflow_folder."<label>"]` table of `config.toml` names a folder of bundles that declares its
  prefix in `workflows.json`. `centurion workflow list` shows the workflows and each problem (`--json` is
  `centurion.workflows.v1`), `centurion workflow install` installs them, and `run start` and `delivery start` take a prefixed
  name such as `acme/extract`. Two workflows with one name are both refused. With no such table, nothing changes. See
  [the guide](docs/guides/workflow-folders.md).

- Evals have `checks` and `scorers`. A check returns `true` or `false` and is where an eval tests the output; a scorer returns a
  score from 0 to 1 and is where a model judges. An eval has at least one of the two, at most 32 of both together, and a name
  is used once across them. Both may return a note. A check that returns a number is refused with a message that says scores
  belong in `scorers`, and a scorer that returns a boolean with one that says pass or fail belongs in `checks`; the case is an
  `error`. **Breaking:** a scorer that returns a boolean, or a check that returns a number, makes its case an `error`, so move a boolean scorer to `checks`. `thresholds` name
  scorers only. The three evals that ship moved to `checks` where they return booleans, with their recordings unchanged. The
  records and `centurion.eval.v1` keep their fields: a check is kind `pass` and a scorer kind `score`.
- The text report of `centurion eval` is shorter: a header line with the eval's name and mode, one line for each case with how
  many of its checks and scores held (`5/5`), one line under a failing case for each check or score that did not hold, with its
  note, and `N passed, M failed`, the time and the cost. It never prints the note of a check that held. The model-call figures
  (calls, tokens, p50 and p95 latency, replayed calls) appear only when the file made a model call. `--verbose` adds every check
  and score, the run ids and the report's path. `--json` is unchanged.
- `centurion eval --new DIR` writes an eval file beside the bundle in `DIR` (`main_eval.lua` for the entry `main.lua`) with the
  sections GRANTS, CASES and CHECKS, an example case that has the input fields the bundle's contract requires, and an example
  check that fails with a message that says to replace it. It runs nothing, takes no other option, refuses a folder with no
  bundle and never overwrites a file.
- The Lua reference no longer says the sandbox has no string patterns: it has no `string.find`, `string.match`, `string.gmatch`
  or `string.gsub`, but `regex` (RE2) is there, and the reference says so.
- `process.exec` gives each root run its own `HOME`: the directory `<worktrees>/<root run id>.home`, beside the run's worktree,
  made empty with mode 0700 at the run's first call and kept for its later ones, so caches a check writes there last for the
  run. It also sets `GIT_CONFIG_NOSYSTEM=1`. A command no longer sees the operator's `HOME`, so the operator's ssh keys, git
  configuration, credential helper and `gh` login are out of its reach, and it cannot push or open a pull request around
  `git.publish`'s gate. A grant that names `HOME` or `GIT_CONFIG_NOSYSTEM` in `env.pass`, `env.allow` or `env.secret` is
  refused (`HOME is the run's own; remove it from env.pass`), so a bundle installed with `HOME` in `env.pass` fails its
  check until the name is removed. A call whose run
  has no directory for its home fails with `home_unavailable`. An agent call's sandbox denies another run's `.home` as it
  denies its worktree. The network is still open, and other variables in `env.pass`, such as `SSH_AUTH_SOCK`, are still the
  grant author's choice.
- Every Codex call also turns off `statsig_gates`, so no remote feature gates are loaded and no Statsig events are sent;
  Codex 0.180.0, which has that feature, is now the lowest version the runner accepts (it was 0.179.0).

## v0.3.0 (2026-12-23)

The first release since v0.2.2. Workflows check, commit and take kept work
from isolated calls, run Claude and Codex under per-vendor grants, and may end
in a draft pull request after a person approves the gate.

- A run can end in a draft pull request after a person's approval. The new capability `git.publish` has two activities:
  `centurion.publish-prepare@1` (`wf.publish_prepare`) records a publication in Centurion's store (the head commit, the commits,
  every changed path, the title and the body) and returns the text the host rendered; `centurion.publish@1` (`wf.publish`) pushes
  the approved head commit to a branch that does not exist on the remote, never with a force, and opens a draft pull request or
  adopts the one an earlier attempt opened. `wf.gate(name, summary, { publication = id })` shows the publication: the store refuses
  a summary that does not hold it, and the gate may be 32 KiB. Approving such a gate takes the new action `publish`, which the
  owner holds and a workflow cannot be granted (migration `0019_publications`). Git and `gh` run from the granted absolute paths
  with a closed environment and no credential variable. `centurion delivery install --publish-url URL --base BRANCH
  [--gh PATH] [--branch-prefix PREFIX]` gives the delivery conductor the grant, so its `pr` gate pushes and opens the draft pull
  request after the approval, and the result names it as `pull_request`; without the options nothing changes. The span
  `centurion.publish`, the counter `centurion.publish.outcomes` (by step, `prepare` or `publish`, and outcome) and the log `publish refused` carry ids
  and codes only. See [the guide](docs/guides/publish-a-draft-pull-request.md).

- `agent call processes ended` names the processes of a call: `processes` lists
  each one the host found as `pid:found_by:start_ms:end` (`signalled`,
  `gone_before_signal` or `left`), and `gone` lists, as `pid:seen_by:start_ms`,
  the ones the host saw during the call and found gone at the sweep, so a
  process that ended first is no longer taken for one that never started. A
  call with an anchor now lists, once a second, the processes the system holds
  the anchor responsible for (`observed=polled`, with the time it took in
  `poll_ms`); the list is observation only and never selects or signals a
  process. `centurion.agent.call_processes` has the new state `gone`.
- A command the vendor reports as failed logs `agent command failed` (info) with
  its `index`, `exit_code`, `sandbox` and `layer=unknown`, and is counted in the
  new `centurion.agent.command_failures` by vendor and sandbox; the call's span
  has `commands_failed`. It is no refusal and `tool_denials` does not count it:
  the host cannot say which layer stopped a command. The command's text is never
  logged.
- Evals of the author-workflow skill and the workflow-author agent, in `evals/author_workflow/`
  (Python standard library and `unittest`; not installed with the plugin). Four cases (a single
  call, a fan-out with a join, a build and test with `centurion.check@1`, a translation) have
  graders that call no model: they install the candidate bundle in a fresh database, run it on the
  fake `claude` and the fake `codex`, and check its grants, spec snapshot and handoff. `make
  test-all` runs this model-free layer. A live runner for Claude Code and Codex refuses without
  `--live`, above its cost ceilings and without a reachable OpenTelemetry endpoint.
- `wf.take(workspace)` merges the work an isolated call kept into the root run's
  shared worktree. It calls the new activity `centurion.take@1` over the new
  capability `workspace.take` (a `{repository}` grant, installed bundles only),
  sending the isolated call's id and nothing else. The merge is a three-way
  `git merge-tree` in the root's own store, under the root's lock, with no
  attribute file read; the repository gains nothing and the kept worktree is not
  read. A conflict changes nothing and ends the run `take_conflict`; so do
  `take_nothing_kept`, `take_worktree_busy`, `take_worktree_changed` and
  `take_failed`. A resumed run answers a take from the earlier run and sets the
  worktree to its state, a take that changed nothing too. Migration `0018` adds `source_run_id` and
  `source_activity_id` to `call_states`, which name the call of the earlier run
  that answered a state. Translated scripts take nothing.
- A process a call's command starts in a session of its own (`setsid`, a double
  fork, `env -i`) now ends with the call on macOS. The host starts the vendor
  program through the new `centurion-call-anchor`, installed beside `centurion`
  and `centuriond`, which the system holds responsible for every process the
  program starts, and ends it after the sweep. Without the anchor program, or
  where the system cannot say, the host watches the call's descendants and logs
  the reason. `agent call processes ended` gains `found_by`, `mark`, `anchor`
  and `fallback`, and `centurion.agent.call_processes` counts the found
  processes by `found_by`; watch for `mark=descendant` and `anchor=lost` on
  macOS, both warnings. A call whose anchor ended before its program did has no
  outcome of its own and marks its worktree unread.
- **Breaking:** `process.exec` admits installed bundles only. A `centurion script
  run` that grants `process.exec` still starts, and its first call now fails with
  the new code `exec_admission_refused`, as the other capabilities that touch the
  world fail a script run; the workflow must be installed with `bundle install`
  and started with `run start` instead, which is how `centurion.check@1`,
  `centurion.commit@1`, the delivery chain and `centurion eval` already run. A
  grant that cannot be read keeps `invalid_grant`. `clock` stays open to every
  origin, now with the reason that it reads the time and nothing else.
- A Codex call has a cost: an estimate from OpenAI's list prices (the Standard tier,
  short context, pinned in the code with the page and the day they were read),
  billed `codex_list_price_estimate`; `codex_unpriced` with no cost for a model
  the table lacks; `subscription` with a cost of 0 when Codex is signed in with a
  ChatGPT plan, read once per process from `codex login status`. `[codex]
  billing` and `[codex_price."MODEL"]` in `config.toml` override the sign-in and
  add a model's rates. Migration `0017` widens the `model_calls` billing check;
  rows from before keep `tokens_only`. `centurion run metrics` adds
  `cost_estimated_usd` and `subscription_calls`. An agent call's receipt and the
  Lua surface do not change; a turn's result carries the cost and billing.
  `max_budget_usd` is still refused for Codex. `cache_write_input_tokens` is
  read when Codex reports it.
- Telemetry, what to watch for the dashboards. Model turns are observed like
  agent calls (`model turn started` and `model turn exited`, component
  `centurion.model`), and `centurion.agent.tokens`, `.cost` and `.duration` gain
  `kind` (`agent` or `turn`), `billing` (tokens and cost) and `outcome` (duration):
  a panel for agent calls alone filters `kind="agent"`. The agent and turn spans
  and the agent exit log carry `gen_ai.usage.*`, `cost_usd`, `billing`,
  `num_turns`, `implementation` and `vendor_session_id`, and the agent span the
  sandbox it ran under (`sandbox`, `network`, `read_dirs`, `deny_read`, `grant`).
  New: `centurion.sandbox.calls`, `centurion.exec.failures` (every failed
  `process.exec`, by activity type and reason), `centurion.worktrees`,
  `centurion.agent.admission_refusals` with the log `agent admission refused`
  (`refusal` names what was refused), `centurion.gate.wait`,
  `centurion.daemon.starts` and `.retirements`, the span
  `centurion.state_store.commit`, `files_changed` and `bytes_changed` on a
  snapshot, and a span `centurion.eval.case` for each eval case. A model's name
  is `unknown` when empty and goes through the engine's label guard, and the
  `tool` of a refusal is a Claude tool as it is, `mcp` or `other`. Capability
  spans are children of the attempt's span (engine pin). No metric is renamed and
  durations stay in milliseconds.
- What telemetry exports of a failure is its code. A store error's message,
  which can hold a path or a statement, was exported by several log records (a model
  call, a call's state and a resume's notes not recorded, among them); each now
  logs `error_code`, and the message stays on stderr. Every exported `reason` and
  `error_code` is a code, and a test checks it.
- The host module is two: `centurion.capabilities` (`src/capabilities/`) holds the
  capabilities and what they stand on, and `centurion.host` (`src/host/`) keeps
  the composition that registers them. The moved modules are renamed
  `centurion.capabilities.<name>`, in the namespace `centurion::capabilities`.
  Nothing a caller sees changes. The boundary check scans both folders.
- Every capability stands on one base, `centurion.capability`, which owns who
  may call it (declared, with no default), the reading of a grant's limits, the
  refusal helper, the lazily started worker pool and the start-time check of a
  grant. The host's chain of grant checks is a loop over the capabilities that
  keeps today's order. Nothing a caller sees changes: failure codes, descriptors,
  schema digests, retry flags and start refusals are the same, and a test pins
  each descriptor. `process.exec`, `clock` and `session.run` are declared open
  to every origin, with the reason recorded in the code (`process.exec` is gated
  by the entry above).
- Four gaps in what an agent call tells the logs, the traces and `run effects`.
  `run effects` names the implementation that answered each `agent.run` call
  (`agent.run/claude-headless@1` or `@2`, `agent.run/codex-exec@1`), where it
  named `claude-headless@1` for every call: the capability answers the engine's
  new `implementation_of(input)` (engine pin). A call a resumed run answers from
  the earlier run has `reused` true and `reuse_source_run` on its span and an
  `agent call reused` record, logs no `agent run started` or `agent run
  exited` and adds nothing to `centurion.agent.tokens`, `cost` or `duration`
  (the counter `centurion.agent.calls_reused` counts it); a call that ran live
  there has `reused` false and `resume_miss`. `agent run started` is now logged
  when the call's process is about to launch, and not for a call that ends
  before. Ending a call's processes is logged as `agent call processes
  ended` (found, ended and left over, their ids and the `.leftover` and
  `.unread` markers) and counted in `centurion.agent.call_processes` by state. A refused Bash command and a
  command Codex declined are logged as `agent tool denied` and counted in
  `tool_denials`, and every refusal names its `layer` (`permission_rule` or
  `sandbox`), also on `centurion.agent.tool_denials`
  ([why did an agent call fail](docs/guides/why-did-an-agent-call-fail.md)).
- Codex calls run under a permission profile the host writes for each call, in
  place of `--sandbox` (which in Codex 0.179.0 reads the whole disk): a call
  reads its worktree, the grant's `read_dirs`, its own temporary directory, the
  repository's git directory (read-only for every call, so a command cannot
  plant a hook or a config filter that the host's git runs) and the Codex
  install, and the standard tool folders (`/usr`, `/opt/homebrew`, `/usr/local`
  and the Command Line Tools, listed in the result's `tool_directories` and
  shown with the grant before a translated run), and nothing else beyond
  `:minimal`'s system paths; `/tmp`, `/var/tmp` and Homebrew's data
  directory `/opt/homebrew/var` are denied. A Codex call's environment sets
  `GIT_CONFIG_GLOBAL=/dev/null`, points `XDG_CONFIG_HOME` into its own `TMPDIR` (git
  then does not warn about the owner's closed `~/.config`) and keeps Apple's tool cache and the compiler's
  module cache in its own `TMPDIR`, so git, a compiler and make run in the
  sandbox, and its private Codex home sits beside the `TMPDIR`, outside the
  profile. A grant's `read_dirs` now applies to Codex calls too, and a read directory that
  holds the host's temporary directory or overlaps the owner's Codex home is refused. Codex cannot
  limit commands to prefixes, so the result of a Codex call with commands
  carries `commands_sandbox_only`. Before its first Codex call a process asks
  the installed Codex, with `codex sandbox` and no model, whether the profile
  holds (a read inside it works, a read and a write outside it fail, and a write in
  `/var/tmp` and a write of the worktree's own `.git` fail); if not,
  every Codex call is refused `codex_unbounded` before launch. The git the
  host runs over a worktree that a process may still be writing (the state
  store's recording and restore, and the workspace snapshot) runs under a
  Seatbelt profile (`sandbox-exec`) that reads the worktree and the
  repository's objects and writes only the store and its index, so a link
  swapped in between git's two looks at a path cannot make it store a file
  outside the worktree. The daemon's reads of a worktree for the live
  workspace (the tree, a file, a file at a spec version) find the repository
  from the root's granted repository, never through the worktree's `.git`, which
  a process of a call can rewrite, and run under the same profile with lazy
  fetches and transports off; a root with no granted repository has no readable
  worktree. A Claude call's sandbox may not write the worktree's `.git`. A call's process group is ended when the call ends,
  whatever the outcome, with every process it started that is still in the
  call's process group or session and began during the call; one that cannot be ended stops
  the recording of its root's worktrees until it is gone. The host's removal of an
  unchanged isolated worktree, the hash of a blob id and the merge that sets a
  worktree to a state run under the same profile (the removal writes only the
  worktree and the repository's record of that worktree, never another
  worktree's; the merge writes only the
  worktree and the store's temporary files), each selected process is looked at
  again right before it is signalled, a Claude call that can edit files is denied
  `Edit(./.git)` and `Edit(./.git/**)`, and a call whose leader's id could not be
  read leaves a `<worktree>.unread` file that stops the recording and removal of
  its worktree. A Claude call's commands may not read
  another run's worktrees, as well as the state stores. The guide records the
  limits: the repository's `config` is readable to a call, Darwin
  notifications cross profiles, and a Claude command's escaped process is not found.
- `centurion delivery start --model VENDOR=MODEL|OLD=MODEL` replaces the
  models of a run's `turn.call` and `agent.run` calls, checked against the
  bundle's grant before any call. `--resume RUN` answers the calls that are
  unchanged from the earlier run `RUN` and runs the rest; its worktree is
  `RUN`'s as the last reused call left it, set at each reused call under the
  root run's lock, so a resumed run can be resumed again. The choices are stored under the
  start's key (migration 16), each shared call's worktree state is kept in a
  store of the run's own outside the repository's git directory, a reused call
  is a `model_calls` row with implementation `reuse`, each miss is stored with
  its place so another process continues the same prefix (a retried miss keeps its first record, and a call is reused
  only when every earlier state outside its group was answered too), and `run metrics`
  counts reused calls under `reused_calls` and lists why calls were missed.
- The command trees of `centurion` and `centuriond` store each name and value
  at its own bound, `max_name_` (22 and 18 characters), and keep `max_text_`
  for help text, so names no longer take the length of the longest help text.
  The release `centurion` (`release` preset, macOS arm64, Homebrew LLVM) is
  smaller: 12,959,360 bytes stripped, from
  18,441,504 (about 30 per cent), with its `__DATA_CONST` segment at 2.3 MB
  instead of 7.8 MB; `centuriond` goes from 9,521,248 to 9,438,880 bytes
  stripped. The engine pin moves to `dbbf4a9` ([docs/engine.md](docs/engine.md)).
- `js2lua.py --read-dir` now allows a Codex call, as the host bounds Codex calls
  by a permission profile that lists the directories (the problem
  `read_dirs_codex` is gone).
- `js2lua.py --run` prints the install answers of the accepted version only and
  names the child bundles it left installed at a version it gave up. An array
  pattern whose value is not known to be a list is the meaning change
  `array_pattern_on_list` (a string gives nil, not its characters). A schema
  with a hexadecimal number is read like any number, and a call whose `vendor`
  is not a literal leaves its schema unchecked.
- `js2lua.py --allow-model VENDOR=MODEL` (repeatable) adds a model to the
  grant for a vendor the script calls, shown with the grant before `--run`
  installs.
- The translator reads flat array destructuring, `const [a, , b] = await
  parallel(...)`: plain names and holes, one evaluation of the value and an
  indexed read per name. A rest element, a default, a nested pattern and a
  pattern in a parameter stay refused by name.
- The translator makes a Codex call's literal schema strict
  (`additionalProperties: false`, every property in `required`; the meaning
  change `schema_made_strict`) and refuses what it cannot as
  `schema_not_strict:<pointer>`, the host's reason, when it translates
  instead of at the call. A literal schema over 16384 bytes is refused for
  both vendors (`schema_too_large`). The translator's and the host's rules
  follow the same test vectors, `src/host/testdata/strict-schema-vectors.json`.
- `js2lua.py --run` without `--version` installs the bundle at the first
  version that is new or unchanged (1, 2, ...), so an unchanged script reuses
  its bundle and an edited one gets the next free version; `--version N` still
  pins one. Every `main.lua` header records the script's SHA-256 and the
  translator's version.
- Every Codex call also turns off `external_agent_memory_import`, so no memory
  from other agents reaches a call; Codex 0.179.0, which has that feature, is
  now the lowest version the runner accepts (it was 0.175.0).
- The workflow library's `on_refusal = "return"` lets a call whose tool use
  was refused return the answer the vendor still gave, as Claude Code goes
  on; each refusal is logged and listed under `refusals` in the run's result
  (`wf.refusals`, `wf.add_refusals`). The default, `"fail"`, is unchanged. A
  `blocked` agent result now keeps that answer. The translator sets the option
  on every call (meaning change `refusals_not_fatal`).
- A version 3 grant's `read_dirs`: directories beside the repository a
  call may read and never write (Claude: `--add-dir`, `Edit(/DIR/**)` denied,
  `denyWrite` with commands; Codex: its permission profile); a call is refused
  for a directory that is missing, not its own real path or overlaps the
  worktrees, the evidence or the state stores. The translator's
  `--read-dir` writes it.
- The translator gives each call that names none a budget from the run cost
  ceiling (at most 20 USD) and the grant's longest deadline, 25 minutes.
- `--wait` through the daemon no longer ends with `resource_exhausted: at most
  64 requests may be open` after about five minutes: the engine's client now
  closes each five-second follow slice that times out (engine pin).
- `compare.py` changes its state file under a lock, so two commands on one
  directory keep each other's updates.
- `js2lua.py --run` warns, before it starts, about each `args.X` the script
  reads that `--input` does not give.

- One process runs a database's work at a time. A runtime claims any run's
  calls and stops the calls it claimed when it stops, so two in-process
  starts that waited on one database ran some of each other's calls, and the
  first to finish killed the other's (SIGKILL, exit 137, the run failing with
  `attempts_exhausted`). `run start`, `script run` and `delivery start` with
  `--wait` in-process now hold `<database>.centuriond.lock`, as `centuriond`
  does, and are refused with `conflict` naming the holder's pid while
  another process holds it.
- An agent call's result has `exit_code` when the host killed its process
  (137 for the SIGKILL of a stop or a deadline), and a process a signal
  ended is `nonzero_exit` with 128 + the signal instead of `invalid_stdout`
  or, after a result line, `completed`. The `agent run exited` record and
  the call's span carry `exit_code`, `signal`, `ended_by` (`host_stop`,
  `host_deadline`, `host_output_limit`, `signal` or `exit`) and `host_pid`
  ([why did an agent call fail](docs/guides/why-did-an-agent-call-fail.md)).

- `centurion.agent@3`: version 2 plus `isolation = "worktree"`, which runs a
  call in a worktree of its own, cut at the root worktree's `HEAD` and set to
  its current state. An unchanged worktree is removed after the call; a changed
  one is kept, its state committed and
  `refs/centurion/calls/<activity id>` pointed at the commit, both in a bare
  store of the root run's own (`states/<root run id>.git`, beside the
  worktrees root), never in the repository: it borrows the repository's
  objects and adds no ref, object or configuration to it, and a filter the
  repository's configuration names never runs when Centurion records a state.
  The result's `workspace.kept` says which call kept its worktree, and
  `workspace.store` names the store. Taking kept work into the root's worktree
  is the owner's for now (the commits are not in the repository, so
  `git merge` does not reach them). The grant's `isolated_worktrees`
  (0 to 64) bounds how many one root run makes. The workflow library sends
  the option, `wf.parallel` runs `centurion-agent-call@3`
  (`library/agent-call-v3`) for an isolated item and returns each item's
  `reply.workspace`, and the translator maps `isolation: 'worktree'`
  (`--isolated-worktrees`, default 16). Versions 1 and 2 are unchanged
  ([agent activity guide](docs/guides/agent-activity.md)).
- The translator translates `try { ... } catch (e) { ... }`: a `throw`, the
  translator's own checks and Lua errors inside the `try` are caught, and an
  activity failure, a library refusal and an engine limit still end the run
  (the meaning change `catch_narrower`). `finally` is not translated
  ([try and catch](plugins/centurion/skills/author-workflow/references/translation.md#try-and-catch)).
- A `parallel` item with a body of its own (`() => { ...; return agent(...) }`,
  `async () => ...`) runs as a child run, one per item, under the helper
  fan-out's rule for the names it reads
  ([helper fan-out and pipeline](plugins/centurion/skills/author-workflow/references/translation.md#helper-fan-out-and-pipeline)).
- The translator resolves options built in a variable: a `const` object, a
  spread of one, `Object.assign` onto a literal, and a helper's parameter
  that every caller fills with literals. The keys that decide the grant or
  the cost must resolve before the run, and the grant is the union of the
  callers' sets; `label`, `phase` and `schema` may come from the run. The
  rest is refused as `dynamic_options`, `dynamic_options_spread` or
  `dynamic_option:KEY`
  ([options built in a variable](plugins/centurion/skills/author-workflow/references/translation.md#options-built-in-a-variable)).
- The run cost ceiling of a translated bundle is shared among a fan-out's
  children: each gets an equal share of what is left and returns what it
  spent, so the tree stays within the ceiling plus the calls live when a
  share was reached
  ([the run cost ceiling](plugins/centurion/skills/author-workflow/references/translation.md#the-run-cost-ceiling)).

- The translator's live comparison check, `compare.py`: a fixture
  repository (tic-tac-toe for the terminal in C, with stubbed functions and a
  `make test` that builds with `cc`), three scripts (a fan-out of a helper
  then a build and a verify call, a pipeline, a plan, build and fix loop)
  whose agents run `make test`, `make ttt` and `cc` in the sandbox, and a
  verdict per pair, `match`, `data_dependent` or `differs`, by structure and
  by end state (read in the Centurion run's own worktree), under 10 USD a
  pair and 100 USD in all. It is tested offline; its live runs are the
  maintainers'
  ([the live comparison check](plugins/centurion/skills/author-workflow/references/translation.md#the-live-comparison-check)).
- Paste and run: `js2lua.py SCRIPT.js --run` translates a Claude Code
  workflow script, prints the grant and the meaning changes, installs the
  bundle, its child bundles and `centurion-agent-call@2`, starts it with the
  delivery profile (24 hours, 4096 attempts) and waits for it. Every
  translated bundle enforces a run cost ceiling, `--max-run-usd` (default
  5 USD): once its calls' recorded cost reaches it, no further call starts and
  the run ends with `run_cost_ceiling`
  ([paste and run](plugins/centurion/skills/author-workflow/references/translation.md#paste-and-run)).
- The translator runs Claude Code's fan-out shapes as child runs: a
  `parallel` whose items call a top-level helper, and
  `pipeline(items, ...stages)`, which runs every stage on each item in order
  with no barrier between items. Each gets a child bundle, written beside the
  bundle in `<out>.children/`; a throw in an item makes it `null`, and an
  activity failure, a library refusal or an engine limit in a child still ends
  the run. The children's logs reach the parent's
  ([helper fan-out and pipeline](plugins/centurion/skills/author-workflow/references/translation.md#helper-fan-out-and-pipeline)).
- A translated call that names no tools gets `Read`, `Grep`, `Glob`, `Edit`
  and `Write`, written into the call and the grant, and commands under the
  prefixes of `--command-prefix`; a Codex call gets `commands.codex`. A call
  whose prompt or `system` carries another agent's output keeps the read-only
  set (the meaning change `implicit_tools_tainted`); the translator reads the
  whole script for that before it translates a call. No translated call gets
  an MCP server ([tools](plugins/centurion/skills/author-workflow/references/translation.md#tools)).
- The workflow translator's catalogue mode: `js2lua.py --catalogue DIR`
  translates every `.js` script under a directory into a temporary directory,
  installs nothing, and prints per script `translated`, its unsupported
  constructs or an error, then the totals per construct and per meaning
  change, the same on every run
  ([translation reference](plugins/centurion/skills/author-workflow/references/translation.md#translate-a-catalogue)).
- `cmake --install` installs the licence notices of the code the programs
  link, as the `third-party-licenses` component under
  `share/centurion/licenses/<package>/`: Centurion, the engine, abseil, Botan,
  etcli-cpp, Glaze, Lua, Quill, RE2, SQLite and uuidv7-h, read from the
  engine's trees at the pinned commit. Configure fails when one is missing
  ([docs/engine.md](docs/engine.md)).
- The construction plan gives each step's status, the guides that need
  something not published say so at the top, and the pull-request template
  asks only for what an outside contributor has.
- `centurion` and `centuriond` parse their command lines with
  [etcli-cpp](https://github.com/locusipse/etcli-cpp). Each binary declares
  one compile-time command tree
  (`centurion.cmd.centurion.tree`, `daemon::command_tree`), and a test requires
  each tree to equal the command surface the binary had before
  (`command-surface.txt`). The commands, options, exit codes and stderr text of
  the commands are the same, and `run watch` and `run metrics` stay in the
  engine's `run` group. What changes is what the parser says: a value of the
  wrong kind (an integer, a duration, a choice) is a parse error with exit code
  2 in etcli's words, before any handler runs, and `--help` pages are etcli's.
  `--check`, `--model` and the packages of `eval` are repeated options and a
  variadic positional, so the hidden `eval --packages` option is gone. A leading
  zero in a number (`--revision 007`, `--round 03`, and the other integers) now
  parses; the old parser refused it. The engine
  pin moves to `5f87a06` ([docs/engine.md](docs/engine.md)).
- The repository is ready to be public: an MIT `LICENSE`, a
  `CONTRIBUTING.md`, and guides, docs and the authoring plugin that state the
  decisions they rely on instead of citing the maintainers' private design
  documents. `docs/direction.md`, a pointer into those documents, is removed,
  and the retired product's docs say where the decision records they cite
  are kept.
- The evals themselves, and a second example that calls both vendors. `lua/turn_eval.lua` evaluates the model call, `centurion.turn@1`,
  with three Claude Code and three Codex cases (a text reply, a choice from
  an enum, a tool request) written so a real model can pass them; the
  read-and-answer example has `main_eval.lua` with two questions whose answers
  are in a small checked-in repository; and the new `diff-summary`
  example is one run in which Claude summarises a diff, Codex lists what the
  summary missed and Claude revises once (the revision is skipped when nothing
  was missed), with an eval over three case diffs. Each eval has its
  `testdata/<name>_eval/recordings.jsonl`, and `centurion eval ./...` passes
  all of them replayed with no login and no key; a test in `make test` runs
  them with the model CLIs out of reach. The turn eval's recordings come from
  an observed live run on Claude Code and Codex (2026-12-15, six of six
  passed). The two examples' were made against the repository's fake `claude`
  and `codex`, which answer these turns from their wording (no marker in a
  case) and a diff turn from its `diff --git` lines; they stay until the
  examples' live findings are settled, when `centurion eval --live --update
  --max-usd N` rewrites them.
- `centurion eval` runs evals written in Lua beside the code. An eval is a `<name>_eval.lua` file next to the bundle it tests (or
  one that names `target = {activity = ...}`): it returns
  `cases` (or `cases_from`, one JSON object per file under
  `testdata/<name>_eval/`), `scorers` (functions of the case and the output that
  return a pass or a score from 0 to 1 and a note, and may judge with a model
  turn through `wf.model`), `thresholds`, `grants` and `concurrency`. `centurion
  eval [PACKAGE...] [--run REGEX] [--out DIR] [--concurrency N]` finds the files
  (`./...` by default; folders starting with `.` or `_` and `testdata` are
  skipped), replays each case against `testdata/<name>_eval/recordings.jsonl`
  and spends nothing. Each eval file gets a runtime, an engine database and a
  store of its own in the output directory (default `<home>/evals/<UTC time>/`),
  never the daemon's: one root run, one child run for each case, `eval_case`
  rows (each with its case's run id) and an `eval_summary` row (store
  migration `0015_eval_records`) and a
  `centurion.eval.v1` report (`report.json`, also on stdout with `--json`).
  `--live` calls the models; a live eval that may bill `claude` or `anthropic`
  needs `--max-usd`: the estimate from the recordings is printed, the run is
  refused when it is above the ceiling, no case starts once the spend reaches
  it (the rest are `skipped`) and the report states any overrun; Codex is
  bounded by the grant's `max_run_tokens`. `--live` alone leaves the
  recordings; `--live --update` rewrites them; `--model VENDOR=MODEL` swaps a
  vendor's model for one live run. Exit 0 when every case passed, 1 when one
  failed, errored or was skipped, 2 for a usage error or an eval that does not
  load. Telemetry carries ids and counts only: the span `centurion.eval` and
  the counter `centurion.eval.cases`. The store's `store.put` gains the kinds
  `eval_case` and `eval_summary` and `store.read` gains `model_calls`, so their
  schema digests changed.
- Model turns can be replayed from recordings. A replay
  runtime, built by `host::replay_runtime_options` over a database of its own
  and never registered in `centuriond`, answers `turn.call` from a recordings
  file by a substitute with the implementation label `replay`. The workflow
  and its Lua run in full and nothing is spent: no CLI is started and no
  connection is made. A turn is matched by the SHA-256 of its input as canonical
  JSON, without `max_budget_usd` and `deadline_ms`; a turn that is not in the
  file fails `not_recorded`, naming the activity and the key. `agent.run` and
  `session.run` fail `not_replayable`. A replayed turn writes a `model_calls`
  row with implementation `replay`, which keeps the recorded usage and cost and
  is counted apart in `run metrics`. The recordings file is JSON lines of
  `{"schema": "centurion.recording.v1", "input_sha256", "input", "result"}`,
  sorted by key and unique. `centurion recording export RUN [--out FILE]`
  writes a run tree's finished turns from its effect log as that file, for the
  root's owner only; a turn recorded without its payloads (`capture: metadata`,
  a pruned call, a call past the effect log's ceiling) is refused by name.
  Telemetry is unchanged.
- A run's model calls are metered in Centurion's store.
  Every finished model turn and agent call, of `claude`, `codex` or
  `anthropic`, writes one `model_calls` row: its root run, calling run,
  activity and attempt, kind, vendor, model, outcome, input, output,
  cache-read and cache-write tokens (null when unreported), cost (null when
  unpriced) and billing, latency and when it ended (store migration
  `0014_model_calls`). A retried attempt writes its own row. `centurion run
  metrics RUN [--json]` sums a root run's rows by vendor and model: calls,
  outcomes, tokens, cost with the count of unpriced calls, and p50 and p95
  latency, as `centurion.run_metrics.v1`. It reads the store without
  migrating it, goes only to the root's owner, and says so when a run has no
  rows, as a run made before the table has none. Telemetry is unchanged.
- A model turn is watched while it runs. Every model
  turn, of `claude`, `codex` or `anthropic`, keeps a progress row while it
  runs: its vendor, the last 4 KiB of the text it has written (never its
  thinking), up to 64 tool uses with their targets and status, and its usage
  so far. The row is written at most once a second and removed when the turn
  ends (store migration `0013_turn_progress_content`). `centurion turn
  progress` prints `centurion.turn_progress.v2`, which adds `vendor`,
  `text`, `tools`, `tools_truncated`, `input_tokens`, `cache_read_tokens` and
  `cache_write_tokens`. The row goes only to the root run's owner, and none
  of it reaches telemetry.
- A Claude model turn works again. Since agent calls began keeping their stream, a version 2 Claude call asks
  for `stream-json`, and a turn still read its stdout as one JSON object, so
  every real Claude turn failed `invalid_stdout`. A turn now reads the
  stream, and the fake streams as Claude does.
- A failed check is in the logs and the trace. The
  engine pin moves to `c321887`, whose capability context carries the
  calling activity's type. Every `centurion.capability`
  span names its `activity_type`, and every `process.exec` span carries
  `exit_status` or `signal` and `timed_out`. A `centurion.check@1` command
  that fails logs `check failed` (warn) with its run, attempt and position,
  and the counter `centurion.check.failures` counts it by reason. The
  check's name, command and output stay in the effect row.
- An agent call is diagnosable from its logs and trace.
  Every version 2 Claude call keeps its event stream, with commands or
  without. Its result lists `tools`: each tool use other than Bash with its
  target and `ran`, `failed` or `denied`. Telemetry adds an `agent tool
  denied` record per refusal, `tool_uses` and `tool_denials` on `agent run
  exited`, the counter `centurion.agent.tool_denials` by vendor and tool, and
  the call's `position` on its `centurion.capability` span, so a span names
  its effect row. Telemetry still carries no target, path or content.
- The delivery chain's step review is told each of the step's checks, its
  command and its exit status, and after a fix pass what that pass addressed.
  Before, it was not told the checks had passed, and in the first run on a
  real repository it blocked a passing fix.
- A refused tool use names its target. A version 2 agent result's
  `permission_denials` entries gain `target`: a file tool's path, or `Grep`'s
  and `Glob`'s pattern and path, cut at 512 bytes. A file's content and any
  other input are never kept, and telemetry is unchanged.
- A delivery build edit blocked by a refused tool use gets a fix pass told
  each refused tool, its target and why, instead of failing the step and
  costing the run a round. Every edit is told that its file tools work only
  inside its working directory.
- A delivery fix pass is fed the first 1 KiB and the last 3 KiB of a failing
  check's output, with a line saying how much was left out. Before, it was
  fed the first 1,500 bytes, so a test runner's failure printed after its
  build was lost.
- When a step fails, the `escalate` and `pr` gates list "Committed on the
  branch since its base" and "In the worktree, not committed" apart, the pull
  request text has an "In the worktree, not committed" section, and the
  conductor's result gains `uncommitted`; `files` now names only what the
  branch's commits hold. A `wf.changes` snapshot marks such a file
  `uncommitted`.
- The delivery conductor refuses a `max_call_usd` above 0.5, the per-call
  limit of every delivery bundle's agent grant, before any stage runs. Before,
  it accepted up to 20 and the run failed at its first agent call.
- The Anthropic API as a third vendor of `turn.call`: `vendor = "anthropic"` calls the Messages API over the
  system's libcurl (7.85.0 or later with HTTPS, now a build requirement),
  streamed on one driver thread, with the key from `ANTHROPIC_API_KEY`.
  Thinking blocks travel as `opaque` content blocks; usage is priced from a
  dated table (`api_list_price`) or left unpriced (`api_unpriced`); new
  outcomes `rate_limited` and `budget_exceeded`. `config.toml` gains
  `[anthropic] base_url` and `ca_bundle`. The store's migration
  `0012_turn_progress` keeps a progress row for each running turn, and
  `centurion turn progress ROOT` (`--json` for `centurion.turn_progress.v1`)
  lists a root run's rows.
- `centurion.check@1` takes `remove_new_files`. When it is true, the check
  removes the untracked, unignored paths that appeared while its command ran,
  and names them in `removed`. The delivery chain's build stage and
  conductor pass it for every check, so test caches and build outputs no
  longer reach a step's commit, the gates or the pull request text. Before,
  the first live run committed `__pycache__/*.pyc`.

## v0.2.2 (2026-12-13)

The first release built for Linux as well as macOS. v0.2.1 was tagged but
never released, because its Linux build failed.

- On Linux, the `dist` preset links the static C++ runtime (libc++, libc++abi
  and libunwind) after the objects, and finds `libunwind.a` beside `libc++.a`
  or under the LLVM root's `lib/`. Before, GNU ld resolved nothing from the
  archives, which came before the objects.
- `centurion annotate` compiles on Linux, where `std::int64_t` is `long`.

## v0.2.1 (2026-12-13)

The Impulsor pin moved to `bb13e5f` so a release built from a tag builds.
v0.2.0 was tagged but never released, because its release build failed:
libghostty-vt refused to build from a tagged checkout.

- `cmake --install` now installs Impulsor's `terminal-licenses` component, the
  licence notices of libghostty-vt and its dependencies, under
  `share/impulsor/licenses/`; the distributed binary links that library.

## v0.2.0 (2026-12-13)

Centurion rebuilt as a harness substrate on centurion-engine, from the tag
`legacy/daemon-final` onward.

- One home: `centurion` and `centuriond` read `$CENTURION_HOME`
  (else `~/.centurion`) and its `config.toml`. The database is `--database`,
  else `$CENTURION_DATABASE`, else `[daemon] database`, else
  `<home>/data/centurion.db`, and its directory is created on first use; an
  on-demand `centuriond` retires after `[daemon] idle_exit`, else five minutes.
  A development build run with no flag, variable or home no longer writes
  `./centurion.db`; pass `--database`.
- The plugin and the delivery chain in the install:
  `cmake --install` puts the marketplace file and `plugins/centurion` (without
  the translator's tests and fixtures) under `share/centurion/`;
  `centurion delivery install --repository PATH` fills in the delivery
  bundles' placeholders and installs the seven delivery bundles
  (the conductor and six stages) and
  `centurion-agent-call@2`, replacing the `sed` loop; the skill's references
  name files by their path inside the plugin, and the plugin's README says how
  to load it into Claude Code and Codex.
- Model turns and tools: `centurion.turn@1` over `turn.call`,
  one turn of Claude Code or Codex with no vendor tool, in content blocks; `centurion.read_file@1` over
  `workspace.read`; `wf.model` and `wf.tool_loop` in the workflow library; the read-and-answer example. The strict-subset check refuses a `const` without a `type` beside it, which Codex's strict mode rejects, before a Codex turn or agent call launches.
- The agent activity `centurion.agent@1` over the `agent.run` capability (#83).
- `process.exec`, `clock` and the `centurion.check@1` activity (#85).
- The workflow authoring skill and agent (#69); preflight of frozen workflow
  bundles with scoped session replay (#71, #72); installed bundle source
  through the engine pin (#73).
- Bounded Impulsor session calls proposed (#42); the Impulsor session
  library pinned and its native fixture capability exercised (#43); Colours
  acceptance coverage and receipts (#41, #45, #46, #47, #48).
- Codex through Impulsor: one authenticated workflow activity (#54), the full
  Codex exec Colours workflow (#57), interactive Codex with verified turns
  (#58, #61, #75), a three-way interactive fan-out and join (#67), headless
  Codex (#77), and `make codex-login` with local login reuse (#52, #59).
- Usage and cost reported by the vendor recorded in headless session
  receipts (#60).
- `run watch` for local workflow runs in the terminal (#44); native live
  terminals with a read-only feed, TUI access and discovery across local
  runtimes (#49, #50, #51, #53).
- Explorer integration: authorizing a live Colours run (#56), retained
  attempt artifacts (#62), approved stdout and stderr from process workers
  (#63), retained Colours history served without resuming workflows (#68),
  and pull-request checks linked to hosted Explorer evidence (#64, #65, #66).
- Engine pin bumps (#38, #84).
- Decisions: the session capability links the Impulsor library (#37); whole
  prompts reach a vendor's agent only through Impulsor (#39); the
  `process.exec` and `clock` capabilities accepted (#81); Centurion keeps its
  own store (#78, #79, #80).
- Docs: `direction.md` split by layer (#35); engine capabilities, Lua
  activities and the effect log recorded as built (#30, #34); owning product
  and inbox named (#33); web behaviour routed to Centurion Explorer (#40);
  verification evidence in the pull request template (#55, #76); branch and
  default-branch rules (#88, #91).

## legacy/daemon-final (2026-12-05)

The last state of the previous product, the `centuriond` daemon with its
console, TUI and gRPC contract. Kept as reference only.

- Adopt the substrate direction and retire the old product docs (#22).
- Assess PR #21 against the substrate direction (#23, #24).
- Rename planar-impulsor to impulsor (#25).

## v0.1.0-alpha.4 (2026-09-23)

- Let a bundle-admitted run be controlled by its admitter (#20).

## v0.1.0-alpha.3 (2026-09-22)

- Compose an extension registry when serving bundles (#19).

## v0.1.0-alpha.2 (2026-09-22)

- Install workflow bundles from a configured directory (#18).

## v0.1.0-alpha.1 (2026-09-22)

First tagged release of the `centuriond` daemon.

- Library consumption and registered extensions.
- Headless client, bundle lifecycle and on-demand host ownership.
- Authenticated gRPC transports: in-process, Unix and TLS.
- Artifact transfer, transport parity and deterministic agent simulator
  fixtures verified; closing release gates run.
