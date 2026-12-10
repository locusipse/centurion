# Centurion

An agent-facing harness substrate: the building blocks a person or an agent
uses to construct, run, watch and evaluate agent loops. Loops are Lua workflows
on [centurion-engine](https://github.com/locusipse/centurion-engine); model
calls and tools are activities, which may be Lua over native capabilities
implemented here.

- Spec, what Centurion does and what is built: [docs/spec.md](docs/spec.md)
- Architecture, how it is built: [docs/architecture.md](docs/architecture.md)
- Construction plan: [docs/substrate-roadmap.md](docs/substrate-roadmap.md)
- Decisions: [docs/adr/](docs/adr/README.md)
- The engine dependency: [docs/engine.md](docs/engine.md)
- Owning product: Centurion, in the products repository
  ([centurion/prd.md](https://github.com/locusipse/products/blob/main/centurion/prd.md),
  private)

**Status:** see [docs/spec.md §Implementation status](docs/spec.md#implementation-status).
The previous product's code, the old `centuriond` with its console, TUI and
gRPC contract, is at the tag `legacy/daemon-final` and its docs are in
[docs/legacy/](docs/legacy/).

## Build

Centurion needs LLVM clang 23+ with its libc++ modules, CMake 4.5+ and Ninja.
The default arm64 macOS build also needs Zig 0.17.1 for Impulsor. See the
[engine toolchain guide](https://github.com/locusipse/centurion-engine/blob/master/docs/toolchain.md)
and [Impulsor build options](docs/impulsor.md).

```sh
git clone git@github.com:locusipse/centurion.git
cd centurion
git submodule update --init extern/centurion-engine extern/impulsor
make -C extern/impulsor git-setup
make build
build/debug/bin/centurion version
build/debug/bin/centurion --help
make test-all
```

## Author a workflow from a spec

Run the [author-workflow skill](plugins/centurion/skills/author-workflow/SKILL.md)
with the approved spec and acceptance-check paths, the target Centurion
executable and activity contracts, and the output directory. It writes Lua
bundles and a preflight handoff. In Claude Code, the
[workflow-author agent](plugins/centurion/agents/workflow-author.md) can do
the same job in a separate context.

From the repository root, register and install the plugin in your authoring
host:

```sh
# Codex
codex plugin marketplace add "$PWD"
codex plugin add centurion@centurion

# Claude Code
claude plugin marketplace add "$PWD"
claude plugin install centurion@centurion
```

Use [local runtime checks](plugins/centurion/skills/author-workflow/references/validation.md)
before handing a bundle to its submitter.

## Watch a local run

Start the daemon with `centurion --database ./workflows.db serve`. Open a second
terminal and run `centurion --database ./workflows.db run watch RUN_ID` with
the identifier printed when the run started. The view shows the latest twelve
events, pending approvals, worker waits and the recorded outcome. Ctrl-C leaves
the workflow running. Redirect output to keep every event in a plain transcript.
Point [Explorer](https://github.com/locusipse/centurion-explorer#run-locally)
at the same database socket and scope to open the same run in a browser.

## Comment on a spec a run waits on

A delivery run that waits at a `spec` gate that takes `revise` takes comments
on the spec's lines. Centurion's store records which gate does: `centurion gate
list` shows the gate's answers, and `revise` is among them. No text of the
summary or the prompt marks one
([ADR-0092](docs/adr/0092-spec-annotations-and-the-revision-loop.md), proposed).
`centurion gate list ROOT --recorded` gives the same list from the store alone,
with no engine database or daemon, for a root run id. The commands:

```sh
centurion annotate show RUN                       # the latest spec version, numbered
centurion annotate add RUN --lines 12-14 --kind replace --text "Say why" --with "New text"
centurion annotate list RUN                       # drafts, batches sent, answers
centurion annotate history RUN --json             # everything the store holds (centurion.spec.v1)
centurion annotate drop RUN c2                    # remove a draft
centurion annotate send RUN                       # one batch; records and answers the gate revise
```

Drafts stay on this machine (`$CENTURION_ANNOTATIONS`, else
`$HOME/.local/state/centurion/annotations`) until `send`. Spec versions,
batches and answers are read from Centurion's store (`CENTURION_STORE`, else
beside the engine's database), never from the run's history. `show`, `add` and
`history` need only that store, with no daemon. `list` and `send` also read the
run tree and the gates the store records, as `gate` does, and `send` records
its `revise` in the store, as `gate approve` records an approval, then answers the
gate through the daemon or the in-process engine database with the ids only. A batch
names the gate it answers by its row in the store (`gate_run_id` and `gate_key`), not by the
engine's question. A rerun of `send` decides what became of an earlier send from the store's
record of the gate's outcome and asks the engine only whether its question still waits: when the
question is answered and the run has not recorded the outcome yet, the gate is `unsettled`, and
`send` sends nothing, keeps the drafts and exits 0 (run it again once the run has continued, with
`centurion serve` or `--local`). No command needs a particular effect capture. A store written
before this change (a development store with batches that name the engine's question) must be
deleted: the spec migration changed in place and no store was released. The delivery conductor answers each batch
with the `centurion-delivery-revise@1` stage, records the new spec version with the
answers and asks the gate again, up to `max_revisions` times (default 3, input of
`centurion delivery start`); approving commits the last version
([delivery chain reference](plugins/centurion/skills/author-workflow/references/delivery-chain.md#comment-on-the-spec)).

## Watch a live terminal

Pass `--live-terminals` to the experimental `centurion colours claude-print`
command to create `terminals.sock` in that run's evidence directory. In a
second terminal, list the active attempts and attach to a session ID from
the list.

```sh
centurion terminal list /absolute/evidence/terminals.sock
centurion terminal attach /absolute/evidence/terminals.sock SESSION_ID
```

Ctrl-C closes the viewer. The Claude print profile withholds screen content.
The viewer can show permitted frames for a profile that publishes them.
The socket serves that one private runtime and closes when the run ends.

To list terminals across runs, place their evidence directories under one
absolute directory you own. Set `CENTURION_TERMINALS_DIR` to that parent,
then use `centurion terminal list` and `centurion terminal attach SESSION_ID`.
You can also pass the parent in place of the socket path. Discovery checks
only immediate private run directories and skips unavailable sockets.

To open that same run in Explorer while it is active, start Explorer with
`EXPLORER_SOCKET=/absolute/evidence/run.sock`,
`EXPLORER_SCOPE=centurion.session`, and
`EXPLORER_TERMINAL_SOCKET=/absolute/evidence/terminals.sock`. Use a short
absolute evidence path to fit both Unix socket paths. The query socket is
read-only and closes at the end of the invocation. The database remains
in the evidence directory. After the invocation ends, run
`centurion colours inspect /absolute/evidence` to serve its retained history
on the same `run.sock` without resuming workflows. Keep Explorer on that
socket and scope, and set `EXPLORER_RECORDINGS_DIR=/absolute/evidence` to
inspect the attempt's recording or artifact.

### Run Codex exec through Impulsor

On the macOS Docker Desktop host with the pinned Colours image already installed,
prepare a new guest. The setup prints its full ID and leaves the ordinary Codex
guest available. Use the same local Docker endpoint for setup and execution.
With the default Docker Desktop context:

```sh
guest=$(scripts/prepare-codex-exec-guest.sh)
make codex-login CODEX_GUEST="$guest"
endpoint=$(docker context inspect --format '{{.Endpoints.docker.Host}}' "$(docker context show)")
build/debug/bin/centurion colours codex-exec "${endpoint#unix://}" "$guest" "$PWD/codex-run-1"
```

The login target reuses a usable local file-backed Codex login. It starts
device sign-in when no usable local login is available.

Add `--all-tasks --live-terminals` to run the full frozen workflow and make
the active attempts visible in both viewers. The fixture oracle checks the
red-then-blue notes and the separate count file. Codex exec publishes attempt
metadata and withholds terminal contents.

For the interactive profile, use `centurion colours codex-interactive` with
the same arguments, on a fresh prepared guest. It waits for a verified
composer, submits one frozen task per terminal, and records the matching
turn IDs and prompt digest. The live viewers can show the approved Codex
screen rows. Use `--all-tasks --live-terminals` for all three tasks with both
viewer sockets enabled. [Interactive turn decision](docs/adr/0077-codex-interactive-evidence.md)

For three concurrent interactive children, prepare and authenticate the
`red`, `count`, and `green` guests. Give the red ID as the primary guest and
the other full IDs as `--parallel-count-guest` and `--parallel-green-guest`.
The joined result has `red`, `count`, and `green` receipts. The regular
red-before-blue workflow still uses one guest.
[Three-way Colours decision](docs/adr/0080-three-way-colours.md)

```sh
red=$(scripts/prepare-codex-exec-guest.sh red)
count=$(scripts/prepare-codex-exec-guest.sh count)
green=$(scripts/prepare-codex-exec-guest.sh green)
for guest in "$red" "$count" "$green"; do make codex-login CODEX_GUEST="$guest"; done
endpoint=$(docker context inspect --format '{{.Endpoints.docker.Host}}' "$(docker context show)")
build/debug/bin/centurion colours codex-interactive "${endpoint#unix://}" "$red" "$PWD/parallel-colours-1" \
  --parallel-count-guest "$count" --parallel-green-guest "$green" --live-terminals
```

Choose a new evidence directory for each run. With the default single-task
command, the host verifies the guest, dispatches the fixed T-001 task and
checks for the expected red line. The private directory holds the run database
and the digest-bound metadata recordings. After inspecting the result, remove the
single-use guest with `docker rm -f "$guest"`. [Codex guest decision](docs/adr/0075-codex-exec-guest.md)

## Run the agent activity

`centurion.agent@1` runs one headless Claude Code call on a prompt, in a git
worktree of a repository you name, and returns a bounded result: the outcome,
the answer, the cost and a recording. Its contract, bounds and refusals are in
the [spec](docs/spec.md#the-agent-activity) and
[ADR-0085](docs/adr/0085-the-agent-activity.md). Everything below uses a real
Claude Code login and spends money, so run it on purpose. The test suite never
does: it runs a fake `claude` (`src/host/testdata/fake-claude`).

**Install.** Build `centurion` (see [Build](#build)). The activity is built in
only when the Impulsor session library is (`CENTURION_IMPULSOR_SESSION`, the
default arm64 macOS build); otherwise a call returns a `launch_failure` with
reason `profile_unavailable`. Claude Code 2.1.337 or later must be signed in
for the same user and on `PATH` as an absolute executable, or named by
`CENTURION_CLAUDE` (an absolute path).

**Grant.** Copy the
[agent-answer example](plugins/centurion/skills/author-workflow/examples/agent-answer/bundle.json)
and replace `repository` in its `agent.run` grant with the absolute path of a
non-bare git work tree, normalized and equal to its real path. The grant also
closes the models, efforts, tools (Read, Grep, Glob, Edit, Write), a budget of
at most 20 USD and a deadline of at most 1,500,000 ms. Each call must lie
within it. Only an installed bundle is admitted: a `script run` that asks for
the grant starts and then fails at the call with `agent_admission_refused`.

**Run.** Install the bundle and start it with its input. `--local` runs it in
this process, so no daemon is needed:

```sh
centurion --database /absolute/agent.db bundle install /absolute/bundle-dir
centurion --database /absolute/agent.db --json run start example-agent-answer \
  --input '{"question":"What does this repository do?"}' --wait --timeout 400 --local
```

A call that does not complete is still a result of the activity, not an error:
its `outcome` (`blocked`, `schema_unmet`, `timed_out` and so on) is in the
activity's result, which `run effects` shows. The example workflow turns a
call that did not complete into the run failure `agent_not_completed` with the
`outcome` in its error; a completed run's result is only `{"summary": ...}`.

**Inspect.** The prompt and the answer are workflow data in the run's history
and in its effect log, so keep secrets out of both. List the calls with
`centurion --database /absolute/agent.db --json run effects RUN`: one
`agent.run` entry per call, with rule `once`, implementation
`agent.run/claude-headless@1` and its state. Re-evaluate a finished run with
`centurion --database /absolute/agent.db run replay RUN`; replay reads the
recorded call and never launches Claude. A call whose outcome is unclear (the
process died mid-call) fails with `effect_outcome_unknown` and is never
launched again. Start a new run to ask again.

**Where things live.** One worktree per root run, shared by its child runs, at
`$CENTURION_WORKTREES/<root run id>`, else
`$HOME/.local/state/centurion/worktrees/<root run id>`. It is a detached
checkout of the repository's `HEAD` when the first call ran, so uncommitted
changes are not in it, and the result's `workspace.base_commit` names it. A
call that is granted Edit or Write changes files there, never in the
repository itself. The recording of each call (a cast of at most 32 KiB, its
SHA-256 in the result) is at `evidence/<run id>/<activity id>.cast` beside the
worktrees root.

**Clean up.** Nothing removes a worktree. After you have read or taken what
you need from it, remove the worktree, its `<root run id>.lock` file beside it
and the run's evidence. Set `root` to `$CENTURION_WORKTREES` when it is set,
else to `$HOME/.local/state/centurion/worktrees`:

```sh
root="${CENTURION_WORKTREES:-$HOME/.local/state/centurion/worktrees}"
git -C /absolute/repository worktree remove --force "$root/ROOT_RUN_ID"
git -C /absolute/repository worktree prune
rm -f "$root/ROOT_RUN_ID.lock"
rm -r "$(dirname "$root")/evidence/RUN_ID"
```

**Live smoke.** Not part of any test and not yet run. It checks the points
the fake `claude` cannot: the flags and exit codes of Claude Code 2.1.339 and
the login under the explicit environment. Run it once against a scratch
repository and record the output in the pull request:

```sh
repo=$(mktemp -d) && git -C "$repo" init -q && echo hello > "$repo/README.md" \
  && git -C "$repo" add . && git -C "$repo" -c user.name=t -c user.email=t@t commit -qm init
repo=$(cd "$repo" && pwd -P)
work=$(mktemp -d) && cp -R plugins/centurion/skills/author-workflow/examples/agent-answer "$work/bundle"
sed -i.bak "s|/REPLACE/WITH/ABSOLUTE/REPOSITORY/PATH|$repo|" "$work/bundle/bundle.json" && rm "$work/bundle/bundle.json.bak"
export CENTURION_WORKTREES="$work/worktrees"
build/debug/bin/centurion --database "$work/agent.db" bundle install "$work/bundle"
build/debug/bin/centurion --database "$work/agent.db" --json run start example-agent-answer \
  --input '{"question":"What does README.md say?"}' --wait --timeout 400 --local
```

Expect a completed run whose result is `{"summary": ...}`. Then
`run effects RUN` shows one `agent.run` entry with rule `once` and an output
whose `outcome` is `completed` and which has `structured.summary`, and the
worktree is under `$work/worktrees`.

## Centurion's store

Centurion keeps what it records about a delivery run in a SQLite file of its own,
beside the engine's database: `$CENTURION_STORE` when that is set, otherwise
`<database stem>-store.db` (`centurion-store.db` for the default `centurion.db`).
The file is created with mode 0600 on the first write, under its own version
table, `_centurion_migrations`. A writer migrates it, except a command while a
daemon serves the database (it asks you to restart `centurion serve`); a reader
migrates nothing and refuses a store a newer Centurion wrote. The store records
which engine database it belongs to and refuses a writer for another one. A
database of `:memory:` has no store unless `CENTURION_STORE` names one. Back up
both files together. The `centurion.store@1` activity, over the `store.put`
capability, writes a plan, a gate, a gate's outcome or a delivery record (request, pull
request, review, decision) to it; a bundle that calls it declares
`{"capability": "store.put", "limits": {"records": ["plan", "gate",
"gate_settlement"]}}`, naming the kinds it writes. The `centurion.store-read@1` activity, over `store.read`,
reads what the CLI recorded for the run (a gate's answers, steering notes); its
grant is `{"capability": "store.read", "limits": {"records": ["gate_answer",
"steering_note"]}}`.
The `centurion.store-document@1` activity, over `store.document`, records each spec
version (and the answers to a comment batch) in the same store and reads the
batches `centurion annotate send` wrote there.
`centurion pr show RUN [--writer W] [--json]`, `centurion review show RUN [--writer W]
[--round N] [--json]` and `centurion request show RUN [--writer W] [--json]` print what a delivery run
recorded (the pull request text, each round's review with its findings and its decision, and the
request that started the run with its limits; `centurion.pull_request.v1`,
`centurion.review.v1` and `centurion.delivery_request.v1`) from the store alone.
`centurion plan show RUN [--revision N] [--json]` prints a recorded revision from
the store alone, with no daemon and no engine database; `--json` is the
`centurion.plan.v1` contract (exit 1: nothing recorded or no store configured; 2:
store written by a newer Centurion). The
[spec](docs/spec.md#centurions-store) has the contract, and
[ADR-0093](docs/adr/0093-centurions-store-and-the-plan-table.md) and
[ADR-0094](docs/adr/0094-gates-answers-and-steering-in-the-store.md) (both
proposed) the decisions.

## Link a pull-request check to Explorer

After CI submits the workflow to the tenant runtime, pass its returned run ID and the public HTTPS origin of that runtime's Explorer deployment to the composite action. The job summary links to the run. Supply `event-sequence` to open a specific event. The action also returns `markdown` for an existing PR comment and `url` for other integrations.

```yaml
- name: Link workflow evidence
  id: evidence
  uses: locusipse/centurion/.github/actions/explorer-link@main
  with:
    origin: ${{ vars.CENTURION_EXPLORER_ORIGIN }}
    run-id: ${{ steps.submit.outputs.run_id }}
```

The configured deployment must retain the run after the job ends. The reviewer signs in through the deployment gateway when opening the link. Generating the link requires no Explorer credential.

## Publish approved process output

A trusted activity worker can wrap a fixed, noninteractive command with `scripts/publish-attempt-output.py`. Supply its private evidence directory, the run, activity, attempt and position from the capability context, and one `--allow-line` per complete line released for viewers. Pass the worker-selected argv after `--`. Enable publication only on profiles that allow full capture. The wrapper preserves the child's exit status. Its bounded feed labels each line by the descriptor on which it arrived and marks withheld lines. Delete the snapshot to expire it. The recorded retry fixture exercises this path for both attempts. [Publication contract](docs/adr/0079-publish-approved-attempt-output.md)
