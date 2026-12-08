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
