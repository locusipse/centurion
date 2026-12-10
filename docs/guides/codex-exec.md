# Run Codex exec through Impulsor

The authenticated Codex exec qualification. The live viewers it enables with
`--live-terminals` are described in [Watch a run](watch-a-run.md#watch-a-live-terminal).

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
viewer sockets enabled. [Interactive turn decision](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0077-codex-interactive-evidence.md)

For three concurrent interactive children, prepare and authenticate the
`red`, `count`, and `green` guests. Give the red ID as the primary guest and
the other full IDs as `--parallel-count-guest` and `--parallel-green-guest`.
The joined result has `red`, `count`, and `green` receipts. The regular
red-before-blue workflow still uses one guest.
[Three-way Colours decision](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0080-three-way-colours.md)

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
single-use guest with `docker rm -f "$guest"`. [Codex guest decision](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0075-codex-exec-guest.md)

