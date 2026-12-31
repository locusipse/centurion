# centurion

Agent-facing harness substrate: the building blocks for constructing, running,
watching and evaluating agent loops. Loops are Lua workflows on
[centurion-engine](https://github.com/locusipse/centurion-engine); model calls
and tools are activities, which may be Lua over native capabilities
implemented here.

This repository is public (MIT, see [LICENSE](LICENSE)). The maintainers keep
the product requirements, the behaviour specification, the architecture
document and the architecture decision records (ADRs) privately; this guide
states the decisions it relies on and does not cite them. Everything this guide routes to is in this repository, in
centurion-engine and impulsor (public), or in project-standards (public).

C++26 with named modules and `import std`, built with CMake presets on the
engine's toolchain, and laid out like centurion-engine and impulsor. The engine
is a submodule at `extern/centurion-engine` ([docs/engine.md](docs/engine.md)).
The previous product's code (the old `centuriond`, console, TUI and gRPC
contract) is at the tag `legacy/daemon-final`. `centuriond` is on the
engine: in-process, on demand
with an idle cooldown, or long-running, over the engine's socket protocol. No
gRPC.

## Context routing table

| If the work is about… | Read first |
|---|---|
| What Centurion is, what it does today and what is built | [README.md](README.md) (its status section), the [guides](docs/guides/) and the commands' `--help` |
| How it is built: boundary with the engine, parts, layout, effect layers, `centuriond`, engine constraints | The Layout section and the Rules below, [docs/engine.md](docs/engine.md) and [docs/impulsor.md](docs/impulsor.md) |
| What each next step builds, where, and what it depends on | [docs/substrate-roadmap.md](docs/substrate-roadmap.md) (the construction plan) |
| Why, for whom, in what order, non-goals | The maintainers keep the product documents privately. The order of the construction steps is in [docs/substrate-roadmap.md](docs/substrate-roadmap.md) |
| The engine pin, how it builds, and the one dependency set | [docs/engine.md](docs/engine.md) |
| The Impulsor session library pin, platform option and fixture test | [docs/impulsor.md](docs/impulsor.md) |
| Workflow engine: replay, runs, activities, extensions, bundles, Lua host surface | [centurion-engine](https://github.com/locusipse/centurion-engine) (`docs/cli.md`, `docs/use-cases.md`, `src/examples/`) |
| Another program driving a run over the socket: `centurion.run.get`, following, answering gates, delegated actors, error codes | [docs/run-contract.md](docs/run-contract.md) |
| C++ style, modules, naming, Doxygen, CMake, tests | [project-standards/cpp](https://github.com/locusipse/project-standards/tree/main/cpp) |
| Pools of slots: `[pools]`, `uses`, `centurion pool run` and `pool list`, leases | [docs/guides/pools.md](docs/guides/pools.md), then `src/libs/pool_lease/` |
| The folders and programs a run may be granted: the question at a start, the typed `yes`, `centurion grant` | [docs/guides/grants.md](docs/guides/grants.md), then `src/host/grant_list.cpp` |
| A bundle's manifest, `rehearsal.json`, `centurion workflow rehearse` and `convert` | [docs/guides/bundle-manifest.md](docs/guides/bundle-manifest.md) |
| Workflow folders: the setting, `workflows.json`, prefixed names, `centurion workflow list` and `install` | [docs/guides/workflow-folders.md](docs/guides/workflow-folders.md) |
| What changed in the tools a workflow can use, `centurion workflow changes` and `check`; adding an entry when you change a tool | [docs/guides/tool-changes.md](docs/guides/tool-changes.md), then `src/tools/changes.json` |
| Authoring a Centurion bundle from a spec | [Author workflow skill](plugins/centurion/skills/author-workflow/SKILL.md), [Lua reference](plugins/centurion/skills/author-workflow/references/lua.md), [runtime checks](plugins/centurion/skills/author-workflow/references/validation.md) |
| The agent activity's two vendors (Claude Code, Codex) and commands under a grant: the version 2 input, grant and result, and a run that mixes them | [Lua reference: version 2](plugins/centurion/skills/author-workflow/references/lua.md#version-2-claude-code-or-codex-and-commands), [the version 2 grant](plugins/centurion/skills/author-workflow/references/validation.md#grant-two-vendors-and-commands), [build-then-review example](plugins/centurion/skills/author-workflow/examples/build-then-review/main.lua), [agent activity guide](docs/guides/agent-activity.md) |
| Model turns with no vendor tool (Claude Code, Codex, or the Anthropic API as vendor `anthropic`), Centurion's tools and the tool loop: `centurion.turn@1`, `centurion.read_file@1`, `wf.model`, `wf.tool_loop` | [Lua reference: model turns and tools](plugins/centurion/skills/author-workflow/references/lua.md#model-turns-and-tools), [the grant](plugins/centurion/skills/author-workflow/references/validation.md#grant-model-turns-and-file-reads), [read-and-answer example](plugins/centurion/skills/author-workflow/examples/read-and-answer/main.lua), [diff-summary example](plugins/centurion/skills/author-workflow/examples/diff-summary/main.lua) (Claude, Codex, Claude in one run) |
| Loading the installed plugin into Claude Code and Codex, where it is in an install and a checkout, what the translator needs | [Plugin README](plugins/centurion/README.md) |
| Evals of the author-workflow skill and the workflow-author agent: cases, graders, the model-free layer, the live runner | [evals/author_workflow/README.md](evals/author_workflow/README.md) |
| Adapting workflows to changed tools: the update-workflow skill, the workflow-updater agent and their evals | [Update workflow skill](plugins/centurion/skills/update-workflow/SKILL.md), [evals/update_workflow/README.md](evals/update_workflow/README.md) |
| Translating a Claude Code workflow script into a bundle | [Translation reference](plugins/centurion/skills/author-workflow/references/translation.md), [translator](plugins/centurion/skills/author-workflow/translate/js2lua.py) |
| Centurion's own SQLite store: its file, location, `migrations/`, the `_centurion_migrations` table, the plan record, the spec record | [Centurion's store guide](docs/guides/centurions-store.md), the Layout entry for `src/store/` below, [SQL migration standards](https://github.com/locusipse/project-standards/blob/main/general/sql-migrations.md) |
| Ending a run in a draft pull request after a person's approval: `git.publish`, `wf.publish_prepare`, `wf.publish`, the `publish` action | [Publish a draft pull request](docs/guides/publish-a-draft-pull-request.md), [Lua reference: publish a branch](plugins/centurion/skills/author-workflow/references/lua.md#publish-a-branch-with-centurionpublish1) |
| Taking the work an isolated call kept into the shared worktree (`wf.take`, `workspace.take`, `centurion.take@1`): the merge, its refusals, its resume | [Agent activity guide: Take kept work](docs/guides/agent-activity.md), [Lua reference: version 3](plugins/centurion/skills/author-workflow/references/lua.md#version-3-a-worktree-per-call) |
| Backing up the database and store and putting one back: `centurion db backup`, `db restore` | [docs/guides/copy-and-restore.md](docs/guides/copy-and-restore.md), then `src/host/database_copy.cpp` |
| The workspace snapshot of a run's worktree: what it records, the store row, `centurion workspace history` | [Centurion's store guide](docs/guides/centurions-store.md) |
| A run's records (request, pull request, reviews and findings, decisions): the rows, `centurion request show`, `centurion pr show`, `centurion review show` | [Centurion's store guide](docs/guides/centurions-store.md) |
| Writing workflow scripts: replay, keys, activity names, style | [project-standards/lua](https://github.com/locusipse/project-standards/tree/main/lua) |
| Recorded architecture decisions | The maintainers keep the ADRs privately; the ADR rule below says when a change needs one, and [docs/documentation-guide.md](docs/documentation-guide.md) where each kind of document goes |
| How the product is tested and verified | The Build and verify section below; tests sit beside the code as `*.t.cpp`, and `make test-all` runs them |
| How-to guides: authoring, evals, watching runs, commenting on a spec, Centurion's store, Codex exec, the agent activity, Explorer links, process output | [docs/guides/](docs/guides/) |
| Why an agent call failed or was blocked: the run page, the refusal records, the span, the effect row, the stream | [docs/guides/why-did-an-agent-call-fail.md](docs/guides/why-did-an-agent-call-fail.md) |
| Writing and running an eval: `_eval.lua`, cases, checks, scorers, `--new`, recordings, the cost ceiling, the report | [docs/guides/write-an-eval.md](docs/guides/write-an-eval.md) (with the three evals that ship: `lua/turn_eval.lua` and the read-and-answer and diff-summary examples' `main_eval.lua`, whose recordings come from live runs), [Lua reference: evals](plugins/centurion/skills/author-workflow/references/lua.md#evals) |
| What changed in each release | [CHANGELOG.md](CHANGELOG.md) |
| Documentation authoring | [docs/documentation-guide.md](docs/documentation-guide.md) |
| The retired product's docs (historical, not authoritative) | [docs/legacy/](docs/legacy/README.md) and the tag `legacy/daemon-final` |
| Raising a need, a bug or a proposal for this repository | An issue on this repository; [CONTRIBUTING.md](CONTRIBUTING.md) says how to send a change |

Register every new README or spec in this table or from a linked document.

## Layout

- `src/libs/config/`: `centurion.config`, Centurion's home directory
  (`$CENTURION_HOME`, else `~/.centurion`), the reader and the writer of its `config.toml`:
  `[table]` headers and string, integer and boolean values, comments; anything
  else fails naming file and line, and unknown tables and keys are ignored.
  `edit` changes the file in place and is Centurion's only writer (other
  programs write this file too): it holds an exclusive `flock` on the file's
  folder (of the file a link leads to), waiting no longer than the caller says,
  keeps every byte a change does not name, renames a new file over the old one
  with its mode and owner, reads again when the file moved underneath it, and
  refuses a file the reader does not accept.
  The test runner gives every unit test its own `CENTURION_HOME` under the build
  directory, so no test writes the real home.
- `src/libs/pool_lease/`: `centurion.pool_lease`, what a holder of pool slots
  gives the commands it runs: a lease file beside the database, kept locked
  while the slots are held and named in `CENTURION_POOL_LEASE`, so that a
  `pool run` inside it does not wait for its own slot; and the label, secrets
  replaced, of a holder outside a run. It imports nothing but the standard
  library.
- `src/libs/script_entry/`: `centurion.script_entry`, the form of a granted
  script, `<label>:./<path>`, which the grant check and the list of approvals
  read alike. It imports nothing but the standard library.
- `src/libs/supervisor/`: `centurion.supervisor`, the library that runs one
  command in its own process group under a deadline, and its test
  fixture tool.
- `src/libs/capability/`: `centurion.capability`, the base every capability
  stands on. A capability is a class that satisfies `capability::definition`
  and is built with `capability::make<T>()`. Its `admission_policy` is required
  and has no default: `admission::installed_bundles_only(code, message)` or
  `admission::open(reason)`, where the reason says why every origin may call it.
  The base owns the admission check (it runs before the grant's limits are
  read), the parsing of the grant's limits (`limits`, `parse_limits`, and an
  optional `verify_grant` for a check the start asks for), `failure` and
  `refuse`, and `lazy_pool`, a worker pool made on first use. A wrapper
  derives `capability::forwarding`, which forwards the descriptor, the admission,
  the grant check and `implementation_of` (the implementation an effect row names,
  which a definition may answer by its input); one that meets a capability with
  no declaration refuses it (`capability::require_declared`). A substitute or a
  test double is declared
  with `capability::declare(implementation, admission)`. `capability::install`
  registers the capabilities and one grant policy that checks their grants in
  the order of the groups, each group's grants in the order the start lists
  them. The tests in `src/daemon/capabilities.t.cpp` walk every composed
  registry and the `session.run` capabilities for a declared admission, call every
  installed-bundles-only capability from generated code and from each mix of
  generated and installed origins, and pin each descriptor and each refusal's
  code, message and retry flag.
- `src/process/`: the `process` domain: the `process.exec` and `clock`
  capabilities, the grant checks that go with them and `centurion.process.install`,
  which registers them, `centurion.check@1` and `centurion.commit@1`.
- `lua/`: the flat Lua library folder: `check.lua` is
  `centurion.check@1` and `commit.lua` is `centurion.commit@1`, both embedded
  in the `process` library at build time. `workflow.lua` is
  the `centurion.workflow` module, and `eval.lua` is
  `centurion.eval` (the loader and the workflow `centurion eval` installs), embedded in the `host` library. `turn_eval.lua`
  is not a module: it is the eval of `centurion.turn@1`, run by `centurion eval
  ./lua`, with its recordings in `lua/testdata/turn_eval/` (from an observed
  live run on Claude Code and Codex, 2026-12-15).
- `src/store/`: `centurion.store`, Centurion's own SQLite file: its location, its migration series under
  `_centurion_migrations`, its identity (the engine database it belongs to), the
  plan, gate, steering, workspace-snapshot, request, pull request, review and decision records, the spec
  record (versions, comment batches, comments and answers, keyed by root run
  and conductor run), the actors and their action grants
  (migration
  `0009_actors_and_grants` creates the person `owner` for principal `local`
  with every grant and the workflow actor `centurion-delivery-conductor` with none),
  the action records that name who acted on a run under which grant (including `publish`, which only a person holds and which
  approving a gate that shows a publication takes, migration `0019_publications`, with the publications, their gate link and
  results) and
  whether it reached the run, and the ready verdicts
  (migration `0010_action_records`), the two kinds of gate (`kind_of`: a question, else an approval), delegated actors
  (`acts_for`, which may hold only `question.answer`) and the route each action took (migration `0020_gate_kinds`), the Codex calls of a run tree and their
  tokens, for the per-run Codex token ceiling
  (migration `0011_codex_calls`), the progress row of each
  running model turn, written at most once a second and deleted when
  the turn ends
  (migration `0012_turn_progress`), with its vendor, the last
  4 KiB of its text, its tool uses with their targets and its usage
  (migration `0013_turn_progress_content`; a reader of a
  store from before 0013 reads the row without them), one `model_calls` row
  for each finished model turn and agent call, with its vendor, model,
  outcome, tokens, cost, billing (the Codex estimate's values from migration `0017_codex_billing`) and latency,
  and `summarize_model_calls`,
  which sums a run tree's rows by vendor and model
  (migration `0014_model_calls`; a reader of a store from before 0014 finds
  none), the eval records, one `eval_cases` row for each scored case (with its
  own run's id, which the store capability looks up from the eval runtime's
  child groups: `store.put` takes `child_group` and `child_item`, never a run
  id) and one
  `eval_summaries` row for each eval run
  (migration `0015_eval_records`; `store.put` writes them as `eval_case` and
  `eval_summary` and `store.read` reads `model_calls` for the spend), and the writer and reader open rules (a
  reader never migrates). It never names an engine table or calls the
  engine's migrator.
- `src/tools/`: `changes.json`, the list of changes of the tools a workflow can
  use, built into the program, and `released.json`, what the last release
  served ([the guide](docs/guides/tool-changes.md)). `centurion.host.tool_changes`
  reads workflows against the list.
- `migrations/`: the store's paired `NNNN_name.up.sql` and `.down.sql` scripts,
  embedded in `centurion.store` at build time. A shipped script is immutable:
  a change is the next pair.
- `src/capabilities/`: `centurion.capabilities`, the capabilities Centurion serves to a workflow
  and what they stand on; nothing here imports `centurion.host`, which registers them. `store_capability` is the
  `store.put` capability behind `centurion.store@1`. `spec_capability` is `store.document` behind
  `centurion.store-document@1`: it writes each spec version to the store and
  reads a stored comment batch, over the same store options.
  `agent_run` runs the agent activity's calls: `claude -p`; for every version 2
  Claude call, `claude -p --output-format stream-json`, whose stream is kept
  and whose tool uses the result lists, and with commands, Bash
  under the grant's prefixes and Claude Code's sandbox
  (`agent.run/claude-headless@2`),
  read by `session_stdout::read_claude_stream`; and, for a
  version 2 Codex call, `codex exec --json` (`agent.run/codex-exec@1`), whose fake is `src/host/testdata/fake-codex`, under a
  permission profile the host writes for each call (`agent_contract::codex_profile_config`; the repository's git directory
  is read-only in it) that `codex sandbox` checks once per process, with no model; `state_store` is the bare
  repository of worktree states for each root run, `states/<root run id>.git`, the only place Centurion commits a
  worktree's state, which never writes the repository's git directory and merges an isolated call's kept work into the
  root's worktree for `workspace_take` (`agent_run::take`, `git merge-tree` in the store, under the root's lock);
  `git_sandbox` applies a Seatbelt profile
  (`sandbox-exec`) to the host's git over a worktree a process may still write (the store's recording, the workspace
  snapshot, the daemon's reads of a worktree and the removal of an unchanged isolated worktree), and `call_processes` finds a call's processes by the marks Centurion set (owner, a start between the call's start and its end, and its process group or session, or the call's anchor being the process responsible for it, or the host having seen it start under the call's leader), never by a sandbox profile, a directory, the environment or an open file, to end them with the call and then the anchor, and gives a test the hook (`signal_only_recorded`) that signals only a process the test recorded; `session_process` starts a call's vendor program through the anchor (`centurion-call-anchor`, `src/cmds/centurion-call-anchor/`) when the system can say which process is responsible for another, and otherwise watches the leader's descendants;
  `codex_cost` prices a Codex call from OpenAI's list prices, pinned with the page and day they were read, and
  decides its billing from how Codex is signed in (`config.toml`'s `[codex]` and `[codex_price."MODEL"]` override
  both); the call's receipt does not carry the result (`result::billed_` is for the row, a turn's result and
  telemetry). `agent_capability`
  checks a Codex call against the grant's `max_run_tokens` from the store
  before it launches. `model_call_record` builds the `model_calls` row of a
  finished call, from a turn's result or an agent call's receipt, and writes it
  (a failed write is logged and never fails the call); `agent_capability` and
  `turn_capability` call it when a call ends, each attempt writing its own row.
  `turn_contract` and `turn_capability` are `turn.call`
  behind `centurion.turn@1`: one turn with no vendor tool, run by
  `agent_run::run_turn` in an empty directory under `centurion.supervisor`,
  not a terminal, with the transcript on stdin and stderr kept as evidence,
  and with the same Codex token ceiling. A Claude turn reads `stream-json`
  (`agent_contract::parse_claude_stream`). While a turn runs, the
  supervisor's `on_stdout_` hands each piece of stdout to
  `session_stdout`'s `line_splitter` and the vendor's `claude_reader` or
  `codex_reader`, and `turn_capability` writes what they show to the turn's
  progress row at most once a second. For the vendor `anthropic` `turn_capability` awaits `anthropic_turn::run` instead:
  the Messages API, streamed, over `https`, whose one driver thread runs
  every transfer on a curl multi handle and resumes the turn's coroutine on
  an executor; `json_check` checks tool inputs and answers against their
  schemas' structural keywords, and the turn's progress row is written on
  the capability's pool. `workspace_read` is `workspace.read` behind
  `centurion.read_file@1`: one regular file of the granted
  repository, opened one component at a time without following a link.
  `git_publish` is `git.publish` behind `centurion.publish-prepare@1` and `centurion.publish@1`: it reads a branch of the
  granted repository through a temporary repository that borrows its objects (so the repository's hooks, remotes and
  configuration do not apply to a fetch or push; the read of the branch head alone uses the repository's own `.git` and its
  configuration, and a global or system remote for the granted address refuses the call), records a publication in the store, and, only when the store shows that a person approved the gate
  that showed it under the action `publish`, pushes the approved head commit without a force and opens or adopts one draft pull
  request; git and `gh` run from the granted absolute paths with a closed environment, and no token variable is passed.
  `telemetry` is Centurion's telemetry:
  `install`, which `centuriond` and `centurion` call first in `main` (the
  engine's OTLP/HTTP JSON exporter only when `OTEL_EXPORTER_OTLP_ENDPOINT`
  names a loopback collector, or a remote one with
  `CENTURION_OTLP_ALLOW_REMOTE=1`, and its log sink beside stderr; the
  `centurion` command keeps Centurion's info records off its stderr), and
  `observe`, the wrapper `compose` puts around every capability: a
  `centurion.capability` span per call (a child of the attempt's span), the agent's and the model turn's
  token, cost and duration metrics, usage under the GenAI names on the span and the exit log, and the agent,
  model, session and snapshot logs; the capability tells `observe` what its result lacks (`launching`, `reused`,
  `missed`, `billed`, `sandboxed`), and a label is a closed set or goes through the engine's guard; a
  span names the calling activity's type, a
  `process.exec` span carries how the command ended, and a failed
  `centurion.check@1` command logs `check failed` and is counted.
- `src/host/`: `centurion.host`, Centurion's composition of the engine: `database_copy` copies the engine's database
  and the store and puts a copy back, on the files alone (`db backup`, `db restore`); `workflow_folders` reads the folders
  `config.toml` lists, without running their code, and installs a workflow under its prefixed name; `rehearsal` walks a
  bundle's scripted cases with every activity answered from the file, compares what they took with its manifest and
  converts a manifest of the earlier form; `grant_list`
  holds the folders and programs each workflow may be granted, by its digests, and holds a start that needs another; the
  registry of its activities and its runtime options, which register the
  capabilities of `src/capabilities/` (it imports them; none imports it). The runtime
  options derive the store's file from the database path and `CENTURION_STORE`,
  and each binary's `main.cpp` resolves `--database` first so the binaries and the test
  fixtures name the same file. The fakes, bundles and fixtures the tests of both folders
  share are in `src/host/testdata/`. `session_run` and `colours_session` (with `colours_live` on a
  build with the Impulsor session library) start the private session runtime and drive the
  `session.run` capabilities through it, so they stay with the composition they build on.
  `recording` holds the key a turn is matched by (the SHA-256 of
  its input as canonical JSON, without `max_budget_usd` and `deadline_ms`),
  the recordings file (JSON lines, sorted and unique) and the export of an
  effect log's turns, and `replay` the substitutes of the replay backend: a
  `turn.call` labelled `replay` that answers from a recordings file and
  fails `not_recorded` on a miss, and `agent.run` and `session.run`
  substitutes that fail `not_replayable`; `host::replay_runtime_options`
  swaps them into a runtime of its own, never `centuriond`'s.
  `model_override` wraps `turn.call` so a live eval's `--model VENDOR=MODEL`
  rewrites the model of that vendor's turns before the real capability sees
  them; any other turn passes unchanged. `start_choices` reads what a
  `delivery start` chose (models, a run to resume from) from the store under
  the run's request key, and `resume` wraps `agent.run`, `turn.call` and `workspace.take` to
  answer an unchanged call from that run's recorded result: it keeps each miss
  with its place in `resume_notes`, sets the root's worktree through
  `agent_run::advance` (under the root's lock, through `state_store`) at every
  reused call, and writes the `call_states` rows (naming the call that answered
  each) and, for all but a take, the `model_calls` rows.
- `src/daemon/`: `centurion.daemon`, `centuriond`'s composition: the
  activity registry and runtime options `centurion` and `centuriond` share,
  their global defaults (the daemon `--daemon auto` starts is `centuriond`,
  with the cooldown `[daemon] idle_exit` of `config.toml`, else five minutes;
  `compose` reads `ANTHROPIC_API_KEY` once and `[anthropic] base_url` (the
  API's own or a loopback `http://` server) and `ca_bundle`;
  the database is `--database`, else `$CENTURION_DATABASE`, else `[daemon]
  database`, else `<home>/data/centurion.db`, and `select_database`, which
  both `main`s call first, reports an unreadable `config.toml` and creates the
  directory of a configured or default database), and `serve`, `serve status` and `serve stop`.
  `serve` takes the start lock (`<database>.centuriond.lock`, held until it
  exits) first, so a second `centuriond` for the database, starting or
  serving, exits at once with `conflict` (the engine's rule for the losers of a
  start race); it then migrates the store before it takes the daemon lock, and
  withholds `interaction.answer` and `run.signal` from socket callers.
  `actors.cpp` holds Centurion's first operations: `centurion.actor.grants`
  and `centurion.actor.list` (reads) and `centurion.actor.add`, `.grant` and
  `.revoke` (mutations, which only a person holding `manage` may make); each
  resolves the caller's principal to a person, and an unmapped principal is
  `not_found`. `actions.cpp` holds the write operations,
  `centurion.gate.answer` (never an approval from a delegated actor, which reaches the runs of
  the person it acts for), `centurion.steer`, `centurion.spec.send` (one
  batch and its `revise`, refused `version_ready` on a version marked ready)
  and `centurion.spec.ready` (a ready verdict, and the signal `spec.ready` to
  the run that recorded its current version; it never answers the spec gate):
  actor and grant check, the store row and its action record in one
  transaction, then the answer or the signal as the caller with ids only, over
  a `run_engine` that is the operation's context in `centuriond` and the
  runtime with `--local`. It also holds the read `centurion.run.get`, which other programs rely on
  ([docs/run-contract.md](docs/run-contract.md), pinned by `run_contract.t.cpp`). `review.cpp` is the capability `spec.review` behind
  the activity `centurion.review@1`: a reviewer workflow
  installed from a file runs `send`, `ready` and `answer` through the same
  handlers, as the workflow actor its calling run's bundle maps to (never an
  input or a scope) and under that actor's action grants, reaching the engine
  as the principal that owns its root. `compose` registers it and `serve`
  binds it to its runtime (`bind_review`); a process that bound none refuses
  every call `review_unavailable`. `workspace.cpp` holds the workspace reads,
  `centurion.workspace.tree` and `centurion.workspace.file`: the run resolved
  to its root as the caller, git's file set of the root's worktree (tracked,
  and untracked but not ignored) through `workspace_changes::read_git`, which
  finds the repository from the root's granted repository (the `repository` of
  its `agent.run` or `workspace.changes` grant, read from the engine database;
  a root with none has no readable worktree), never through the worktree's
  `.git`, and runs confined, a file
  read only when its real path stays in the worktree and in that set, at most
  1 MiB, and, at a spec version, the store's spec text, git at the joined
  snapshot's base or head, the snapshot's hunk (`diff_only`), `not_recorded`
  or `no_snapshot`. The stream `centurion.workspace.watch` sends the live
  tree, then each file `added`, `changed` or `removed`: every watch of a root
  shares one poller, with no thread of its own, that lists and `lstat`s the
  worktree at most once a second when a watch polls, hashes a file of at most
  1 MiB whose size or mtime moved, and keeps at most 1,024 change events; a
  watch that falls behind is sent the tree again. They write nothing.
  `telemetry.cpp` observes every `centurion.*` call (`observed_call`, over
  `centuriond`'s operations and the write handlers `--local` runs): a
  `centurion.operation` span in the run's trace, `centurion.operation.duration`
  and an `operation accepted` or `operation refused` record with the actor,
  grant, run and code the handler noted, plus the gate, steering, spec batch
  and ready records; a workspace call carries a path's SHA-256, never the path.
- `src/libs/process_identity/`: `centurion.process_identity`, the unique id
  the system gives a process and the process it holds responsible for it, which
  only macOS says; the host and the anchor program share it and it imports
  nothing but the standard library.
- `src/cmds/centurion-call-anchor/`: the `centurion-call-anchor` binary, which
  `session_process` starts a call's vendor program through (installed beside
  `centurion` and `centuriond`; `--version` and `--help` answer, nothing else is
  for a person). It is the leader of the call's terminal session; it starts a
  copy of itself with the responsibility disclaimed, and that anchor starts the
  program, leaves the terminal, reports the program's end and stays until the
  host ends it, the host ends or the call's deadline and 300 seconds pass. It
  links only the system library. Its tests run the built binary.
- `src/cmds/centuriond/`: the `centuriond` binary, which runs that `serve`;
  `serve` is implied when its command line names no command. Its command
  line is a compile-time etcli-cpp tree, `daemon::command_tree`
  (`daemon.cppm`); `command-surface.txt` lists the commands, positionals and
  options it had before the move to etcli-cpp, and
  `centuriond.t.cpp` requires the tree to equal that list.
- `src/cmds/centurion/`: the `centurion` binary: the engine's command
  families over Centurion's runtime options (`serve` is `centurion.daemon`'s,
  an alias of `centuriond`), with `--daemon auto` as its default
  (`daemon_defaults`). The command line is one compile-time
  etcli-cpp tree, `tree.cppm` (module `centurion.cmd.centurion.tree`): the
  engine's families (`run` carries `run watch` and `run metrics` as extras of
  the engine's family), `serve`, and Centurion's own commands,
  in a capacity profile sized to the tree: `max_name_` bounds names and
  values, `max_text_` help text, so its help texts are whole; its
  constant needs `-fconstexpr-steps` (`CMakeLists.txt`). `application.cpp` binds
  the typed handlers (`<command>_arguments`, read with `field<"--x">`) to the
  tree's paths; `command-surface.txt` lists the commands, positionals and options
  `centurion` had before the move to etcli-cpp, and
  `centurion.t.cpp` requires the tree to equal that list. A command that acts goes through the
  `centuriond` that serves the database, or one it starts on demand, and
  `--local` or `--daemon never` acts in-process, refused while a daemon
  serves (tests build the tree with `join`, so none starts a daemon unasked;
  `daemon_mode.t.cpp` runs the built `centuriond`), plus `workflow list` and `workflow install` (`workflows.cpp`, which `run start` and `delivery start` of a
  prefixed name also call), `workflow rehearse` and `workflow convert` (`rehearse.cpp`), `run watch` (which names each finished
  agent call's vendor), `gate` and `steer` (`gate
  approve|reject` and `steer` call `centurion.gate.answer` and
  `centurion.steer`; `--local` runs the same handler in-process), `actor`
  (`list`, `add`, `grant`, `revoke` over the actor operations; `--local` runs
  the same handler in-process), `spec ready` (`centurion.spec.ready` on the
  latest version),
  `annotate` (spec comments; every reader reads the store without
  migrating, `history --json` is `centurion.spec.v1`; `send` calls
  `centurion.spec.send`, and with `--local` the same handler in-process), `delivery start` (the
  delivery budget), `plan show` (reads the store alone),
  `pr show`, `review show` and `request show` (the pull request, review and request records), `workspace history` (the recorded snapshots), `turn
  progress` (the progress rows of a root run's running model turns, of
  every vendor, `centurion.turn_progress.v2`, which Explorer's live view
  polls),
  `run metrics` (the `model_calls` rows of a root run summed by vendor and
  model, read without migrating and only for the root's owner,
  `centurion.run_metrics.v1`), `eval` (`eval.cpp`: finds the `_eval.lua` files, loads each one
  with the engine's `check_script`, installs a generated eval bundle and runs it
  on a runtime of its own made by `daemon::compose_eval`, in replay over
  `recordings.jsonl` or live, with the cost ceiling, the `centurion.eval.v1`
  report, the text report (a line for each case; `--verbose` adds every check) and the telemetry; `--model` repeats and the
  packages are a variadic positional; `--new DIR` writes an eval file beside the bundle in `DIR` and runs nothing), `recording export` (a run tree's
  finished `turn.call` rows from the engine's effect log, through the daemon or
  in this process, as a recordings file, for the root's owner),
  `open_store_writer` (a command's store open: it migrates only when no daemon
  serves the database, and refuses an action, `store_write::action`,
  as `daemon_serves` while one does) and `version`.
- `plugins/centurion/skills/author-workflow/examples/`: one folder per example
  bundle (`bundle.json`, `main.lua`). `read-and-answer` and `diff-summary` also
  hold `main_eval.lua` and `testdata/main_eval/` (recordings and cases; the
  first a fixture repository that needs `git init`); `eval.t.cpp` replays the
  three shipped evals with no login, key or model CLI.
- `evals/author_workflow/`: the evals of the author-workflow skill (a Python package of the standard library
  and `unittest`; never installed). `make test-all` runs its model-free layer against the built `centurion`
  and the fakes; the live runner needs `--live` and the owner's go-ahead
  ([README](evals/author_workflow/README.md)).
- `evals/update_workflow/`: the evals of the update-workflow skill, on the same runner; also in `make test-all`
  ([README](evals/update_workflow/README.md)).
- `plugins/centurion/` is installed by `cmake --install` under
  `share/centurion/plugins/centurion` beside the marketplace file in
  `share/centurion/.claude-plugin/`, without the translator's `test_*.py` and
  `fixtures/`, and without the comparison check, `compare.py` and `compare/`
  (the top-level `CMakeLists.txt`).
- `cmake/`: target helpers, the architecture check, the LLVM toolchain and
  lint, as in impulsor. `extern/centurion-engine/`: the engine.

## Owning product and requests

Centurion is the product this repository builds. To raise a need or hand off
work, open an issue on this repository; before starting work, check its open
issues. Requests and design discussions that need the maintainers' private
design documents are answered in the issue.

## Rules

- **Engine boundary.** The engine never learns the words plan, spec,
  comment, annotation, model, prompt, token or tool. A feature an application
  with no AI in it could not use belongs here, not in the engine. A feature
  Centurion needs from the engine lands there first, then the pin moves here in
  its own change. Application data (plans, gates and their answers, steering
  notes, snapshots, request and review records) lives in Centurion's own store: the engine
  carries ids and opaque payloads, and readers read the store.
  `scripts/check-boundary.py` fails when the store or its migrations name
  `ATTACH`, the engine's migrator or an engine table, when a registration the
  engine sees (an activity, capability, signal or interaction prompt in
  `host.cpp`, the capability files of `src/capabilities`, `src/host` and `src/daemon` or `lua/workflow.lua`, or an activity-key
  template in `lua/*.lua`) contains one of those
  words, or when `src/cmds` parses `[gate ` or reads a signal payload. One signal name, `spec.ready`, and one capability name, `spec.review`, contain one of those
  words; the check accepts exactly these names as listed exceptions. It runs
  in `make test` as `centurion.docs.boundary`, with a self-test that plants each
  violation. A rejected gate's reason is the person's text and stays in the
  store: `wf.fail` and `wf.log` never copy it into the engine's run record.
- **Telemetry carries ids, never content**: no prompt, response, tool input or output, spec or comment
  text, gate reason, steering note, file path or file content in a span, a
  metric or a log record; `src/daemon/telemetry.t.cpp` plants one and
  searches the export. Diagnostics go through the engine's log module with a
  `centurion.<area>` component; messages for the user stay on the command's
  output. A change that adds something worth watching says so in its pull
  request, so the maintainers can add it to their dashboards, which are not
  public.
- **ADR first** for anything that changes Centurion's own contracts: activity
  contracts (model call, tools, sandbox), capabilities and their grants, the
  content-block message format and provider adapters, the run-event stream,
  eval and trace records, Centurion's own tables, security boundaries, or a
  dependency outside the convention.
  Engine-surface changes need an engine ADR. The maintainers keep the ADRs
  privately, so a change to a contract needs an ADR before it merges: say so in the
  pull request and the maintainers write or ratify it. Accepted ADRs are immutable.
- **C++** follows [project-standards/cpp](https://github.com/locusipse/project-standards/tree/main/cpp), as the engine does: named modules `centurion.<name>`,
  namespaces `centurion::<name>`, `snake_case`, private members with a leading
  underscore at the top of the class, a `@file`/`@brief` on every `.cppm` and a
  `///` contract on every exported declaration, expected failures as
  `std::expected`, never `assert()` for invariants.
- Create targets only through `centurion_add_module()` /
  `centurion_add_executable()` ([cmake/targets.cmake](cmake/targets.cmake)).
  Tests live next to the code as `*.t.cpp` (Catch2).
- **Dependencies:** keep the engine's pinned package set shared
  ([docs/engine.md](docs/engine.md)). Never `find_package`, `FetchContent`
  or git sources for third-party dependencies. First-party Impulsor is
  pinned as a library-only source submodule ([docs/impulsor.md](docs/impulsor.md)).
  One exception: the system's libcurl, 7.85.0 or later with HTTPS, found by
  [cmake/libcurl.cmake](cmake/libcurl.cmake) and linked only by the capabilities
  library, whose `centurion.capabilities.https` is the only code that includes curl's
  headers ([docs/engine.md](docs/engine.md#the-systems-libcurl)).
- **A change of a tool adds its entry** to `src/tools/changes.json` in the same
  change: an activity, a capability, a function or the code of the library, a
  library child, a surface or the manifest form. A test fails without it, except
  for changed behaviour of a capability under the same schemas, which only you
  can write there ([the guide](docs/guides/tool-changes.md)).
- **Docs** change in the same commit as what they describe. The design
  documents (spec, architecture, ADRs) are the maintainers', kept privately,
  and change in step with the change here. One source of truth per fact: link,
  never duplicate.
- **Comments state the reason in words.** A comment, a help text, a message or
  a test name never cites a private document by its ID (an ADR or proposal
  number, a check, requirement or section number): say the reason in a short
  clause instead.
- **Keep workflow authoring guidance in sync.** When a change affects the
  author-facing Lua surface, activity or capability contracts, grants,
  bundle format, or validation and submission commands, review the
  [authoring plugin](plugins/centurion/) and its skills, agent instructions,
  references and examples, along with the relevant agent guides. Apply the
  same check when an engine pin changes one of these surfaces. Update
  affected guidance in the same change, rerun affected examples against
  the target runtime, and summarize the check in the PR's Verification
  section.
- **Docs by layer**
  ([documentation standard](https://github.com/locusipse/project-standards/blob/main/general/documentation.md#layers)):
  product content (why, for whom, in what order) is not written here; it is
  in the maintainers' product documents. Behaviour, construction and decisions
  are the spec, the architecture and ADRs, kept with them. This repository
  holds how to use and build what exists. A construction step's status is
  recorded in [docs/substrate-roadmap.md](docs/substrate-roadmap.md) in the same
  change that builds it.
- **Git.** Name branches as the git rules say, never commit
  to `main`, open draft pull requests; a maintainer merges. Conventional commit
  subjects, signed off (`git commit -s`). Bug fixes start with a failing test
  committed first, its subject starting `Red test:`
  ([git rules](https://github.com/locusipse/project-standards/blob/main/general/git.md)).
- **The legacy tag is reference only.** Bring code back from
  `legacy/daemon-final` only when a construction step needs it, rewritten
  onto the engine's libraries.

## Build and verify

```sh
git submodule update --init extern/centurion-engine extern/impulsor
make -C extern/impulsor git-setup
make build                    # PRESET=debug|asan|tsan|release, default debug
make test-all                 # format check, doc lint, SQL lint, unit and docs tests (the engine-boundary check), discovery, the translator's and the skills' evals' run tests; runs every step and lists the ones that failed
make test PRESET=asan
make sql-lint                 # SQLFluff (sqlite dialect) over migrations/; part of test-all
```

The migration tests are the `[store]` cases in `src/store/store.t.cpp`: fresh
initialization, a repeated and a racing migrate, revert and reapply, a tampered
applied script and an unknown applied version, readers that write nothing (an
unmigrated file, a store that is behind, one that is ahead), the spec record's
write rules, and a grep that the store names no engine table. The `[store]` cases in `src/capabilities/store_capability.t.cpp` cover the
capability (write, retry past the commit, replay and resume, conflict, refusals, location)
and the one in `src/cmds/centurion/centurion.t.cpp` checks that `main`'s
database resolution agrees with the engine's. They run in both presets. SQLFluff must be installed (`sqlfluff` on the
`PATH`, or `make sql-lint SQLFLUFF=<absolute path>`).

Run both `make test-all` and `make test PRESET=asan` before reporting work
done. `make fmt` formats; `make cpp-lint` is advisory. The toolchain is the
engine's: LLVM clang 23+ with its libc++ modules, CMake 4.5+ and Ninja (engine
[docs/toolchain.md](https://github.com/locusipse/centurion-engine/blob/main/docs/toolchain.md)).
