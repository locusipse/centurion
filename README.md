# centurion
Agent-facing harness substrate

Centurion is the set of building blocks a person or an agent uses to construct,
run, watch and evaluate agent loops. Loops are Lua workflows on
[centurion-engine](https://github.com/locumipsum/centurion-engine); model calls
and tools are native activities. Its product shape is CI for agent loops. See
[docs/direction.md](docs/direction.md) and
[docs/substrate-roadmap.md](docs/substrate-roadmap.md).

**Status:** the direction changed on 2026-12-05 and the code has not caught up.
`main` still ships the previous product, documented below: a daemon
(`centuriond`) that owns workflow execution, a terminal console CLI
(`centurion`), and its own embedded copy of the engine modules.

## Layout

| Path           | What                                                               |
|----------------|--------------------------------------------------------------------|
| `src/lib/activity/` | `centurion::activity` — registry and durable coroutine workers (moving to centurion-engine) |
| `src/lib/async/`   | `centurion::async` — coroutine tasks, executors, structured scopes (moving to centurion-engine) |
| `src/lib/client/`  | `centurion::client` — protocol client with no execution dependency  |
| `src/lib/http/`    | Bounded libuv/libcurl transport and incremental SSE framing       |
| `src/lib/identity/` | Shared UUIDv7 generation and stable cross-command identifiers     |
| `src/lib/model/`   | Provider-neutral failures and OpenAI chat normalization           |
| `src/lib/workflow/` | `centurion::workflow` — durable evaluation workers and supervisor (moving to centurion-engine) |
| `src/lib/lua/`     | `centurion::lua` — source-only sandboxed Lua evaluator (moving to centurion-engine) |
| `src/lib/store/`   | `centurion::store` — durable SQLite state (engine repositories moving to centurion-engine) |
| `src/cmd/daemon/`  | `centuriond` — daemon engine and private service/server adapters     |
| `src/cmd/cli/`     | `centurion` — terminal commands and client transport adapter        |

## Build

Modern C++23, built with CMake (4.3+) and Ninja using Homebrew LLVM clang +
libc++. Configure, then build, via presets:

```sh
cmake --preset debug          # or: release, asan, tsan
cmake --build --preset debug
```

Binaries land in `build/<preset>/bin/` (`centuriond`, `centurion`). Builds are
out-of-source (in-source `cmake .` is rejected). See [CLAUDE.md](CLAUDE.md) for
the full toolchain notes — modules / `import std;`, why the toolchain is pinned,
and editor/clangd setup.

## Daemon

The current daemon applies checked migrations before it starts its durable
activity supervisor. It uses a dedicated serialized coroutine event-loop thread
and stops its structured worker scope on `SIGINT`, `SIGTERM`, or an injected
`std::stop_token` when hosted in-process:

```sh
build/debug/bin/centuriond --database ./centurion.db
```

The daemon reads migrations from the source tree by default. Packaged layouts
can relocate them with `--migrations <directory>`; an explicit flag takes the
place of that build-time default without changing migration ordering or
checksum validation.

Two bounded operational modes are useful for development and deployment:

```sh
build/debug/bin/centuriond --database ./centurion.db --migrate-only
build/debug/bin/centuriond --database ./centurion.db --once \
  --max-workflows 1 --max-activities 4
```

`--migrate-only` applies migrations without starting workers. `--once` recovers
interrupted auto-resumable workflow projections, recovers expired leases, fires
due durable timers, drains the activities that are currently claimable within
the configured concurrency bound, and exits. Recovery preserves paused and
user-waiting runs and records suspension/resumption in workflow history. The
only built-in activity handler in this initial runtime slice is the pure
`fake.echo` test activity. Definitions frozen with `engine_version = "fake-1"`
use the built-in deterministic evaluator, which currently completes a run with
its input as the result. A definition whose frozen source is exactly
`fake.echo(input)` instead emits one durable `fake.echo` command, stops at the
activity boundary, and completes from a fresh history replay after the activity
result commits. Definitions using `engine_version = "lua-5.5"` execute frozen
Lua source in a fresh restricted state with the completion-only
`workflow.complete(result_json)` host surface. New definitions can select
`engine_version = "lua-5.5-v1"` to add `workflow.input()` and
`workflow.activity(command_key, activity_type, input_json)`. The v1 activity
surface emits pure, single-attempt durable commands; a fresh evaluation replays
recorded results in command order and the worker rejects any contract mismatch
as nondeterministic before scheduling another effect. Other engine versions
remain runnable until a compatible evaluator is registered.

## CLI

The `centurion` terminal client drives three `run` subcommands—`start`, `show`,
and `watch`—through the daemon. The default profile uses the authenticated
loopback protocol; the closed `client.json` profile described under
[configuration and credentials](#configuration-and-credentials-centurion)
may instead select Unix-socket or mutual-TLS gRPC. It never opens the daemon
database or executes workflow logic locally. Start `centuriond` first; the
client resolves configuration from `~/.centurion/` (or `--config-dir <path>`).

```sh
build/debug/bin/centurion run start --input '{"goal":"demo"}'
# 019f53e9-f887-7e80-a4a6-293b20427fd4 RUN_STATUS_PENDING
```

`run start` resolves the built-in `fake.echo` definition by default and
accepts `--definition <id>` to target any other registered definition,
`--input <json>` (a canonical JSON object, defaults to `{}`), and
`--request-id <uuidv7>` to re-issue idempotently (the same request id always
returns the same run; re-issuing it with different `--input` exits 4). When
`--request-id` is omitted, the client generates one through the shared
command-neutral identity contract; that contract also owns the built-in
definition identifier consumed by the client and durable store.

```sh
build/debug/bin/centurion run show 019f53e9-f887-7e80-a4a6-293b20427fd4
# run_id: 019f53e9-f887-7e80-a4a6-293b20427fd4
# status: RUN_STATUS_COMPLETED
# input: {"goal":"demo"}
# result: {"goal":"demo"}
# last_event_sequence: 7
```

`run show` prints the run's committed status, input, result or error (when
terminal), and last committed event sequence.

```sh
build/debug/bin/centurion run watch 019f53e9-f887-7e80-a4a6-293b20427fd4 \
  [--after <sequence>]
```

`run watch` streams one line per committed event, in strictly increasing
sequence order, shaped `<sequence> <event-type> <json>`, for example:

```
2 workflow.status_changed {"id":"019f53ea-0815-...","run_id":"019f53e9-f887-...","sequence":"2","correlation_id":"019f53e9-f887-...","created_at":"2026-07-12T01:21:14.261Z","status_changed":{}}
```

`--after <sequence>` resumes from an exclusive cursor—useful to pick up
losslessly after a prior `run watch` exits (including via Ctrl-C). The daemon
owns live notification and its polling fallback. `run watch` follows until the
run reaches a terminal event or a SIGINT is delivered, and exits 0 in both
cases; `run show`/`run watch` on an unknown run id exit 3.

### Interactive console

The REPL and TUI are daemon clients, not workflow runtimes. Both negotiate the
same `centurion.v1.ConsoleService`, command catalog, and health capabilities;
both rebuild the same durable transcript and linked-run projection after a
disconnect.

```sh
centurion                       # default: open the full-screen TUI
centurion --session 019f...     # reconnect in the TUI

centurion repl
# connected session 019f...
# centurion> /help
# centurion> /workflow run 00000000-0000-7000-8000-0000000000f1 {"goal":"demo"}
# centurion> /quit

centurion repl --session 019f...  # reconnect to that durable session
centurion tui --session 019f...   # compatibility spelling for the TUI
```

A leading flag opens the TUI only when no verb follows it. `--config-dir` is a
global option, so it may be written on either side of the verb — these are the
same command:

```sh
centurion --config-dir ~/.centurion-alt run show 019f...
centurion run show 019f... --config-dir ~/.centurion-alt
```

Without `--session`, either client creates a new durable console. Ordinary
non-blank text starts the builtin `interactive.chat.turn` workflow only when
health reports a qualified streaming-chat route; an unavailable model provider
does not disable console inspection or supported slash commands. `/session list`,
`/session show`, `/workflow list`, `/workflow show`, `/workflow run`, `/run list`,
`/run show`, `/run follow`, `/run pause`, `/run resume`, `/run cancel`,
`/interaction list`, and `/interaction answer` become available only
from the daemon capabilities that back them. The catalog also advertises
unavailable commands with the exact required capability instead of letting
either client guess support. Press Tab in either client to use daemon-derived
completion; `/help` and the TUI transcript render that same full catalog,
including degraded capability diagnostics.

Workspace registration and selection remain explicit protocol operations:

```sh
centurion workspace register --mode host-native --path /absolute/project --name project
centurion workspace list
centurion workspace select --session <console-id> --id <workspace-id> --revision <revision>
centurion workspace unregister --mode host-native --id <workspace-id> --revision <revision>
```

Inside the REPL or TUI, `/workspace list` and `/workspace select <id>
<revision>` use the same daemon service. The last successful selection response
is shown with identity, revision, and status for that client process; an
explicit console switch clears it because the five-method v1 contract has no
selection query. No client infers a workspace from its current directory.

The current daemon catalog is version 9. Availability is negotiated per
command; a command shown as unavailable remains visible in help and completion
with the capability needed to enable it.

| Command | Capability / behavior |
|---|---|
| `/help [command]` | Always available; renders the negotiated catalog. |
| `/session list`, `/session show` | Always available for the authenticated principal. |
| `/workflow show <definition-id>`, `/workflow run <definition-id> [input-json]` | Always available; `run` starts and links the frozen definition. |
| `/workflow list [page-token]` | `centurion.console.workflow_list`; returns bounded definition summaries. |
| `/models list [provider] [state] [page-token]` | `centurion.console.models_catalog`; lists bounded daemon-authoritative catalog rows and continuation state. |
| `/models explain <provider>/<model>` | `centurion.console.models_catalog`; explains one exact identity, readiness, eligibility, and safe provenance. |
| `/models select auto\|<provider>/<model>` | `centurion.console.models_selection`; revision-fences the durable selection for this console. |
| `/models refresh` | `centurion.console.models_refresh`; reruns authenticated discovery and exact trusted-route qualification. |
| `/run list [page-token]`, `/run show <run-id>` | `centurion.console.run_query`; only selected-console-linked runs are visible. |
| `/run follow <run-id> <after-sequence>` | `centurion.console.run_query`; the cursor is required and exclusive. |
| `/run pause <run-id>`, `/run resume <run-id>`, `/run cancel <run-id>` | `centurion.console.run_control`; selected-console authorization and durable control semantics apply. |
| `/interaction list [status] [page-token]` | `centurion.interactions`; status is `pending`, `answered`, `expired`, or `cancelled`. |
| `/interaction answer <interaction-id> <answer>` | `centurion.interactions`; the complete remaining text is one answer. |
| `/model explain`, `/session close` | Reserved catalog entries; currently unavailable. Use plural `/models explain` and `:close` for the implemented paths. |

`/models refresh` is the operator recovery command after provider login,
provider restart, or a failed discovery generation. Success replaces readiness
atomically; failure records a redacted failed snapshot and disables new chat
admission until a later successful refresh. It does not erase the last
successful generation retained for audit. Ordinary text is admitted as chat
only after health reports an executable qualified route. Auto freezes an
ordered compatible candidate set; it may cross identity only for a pre-effect
availability-class failure and shares a maximum of three attempts. An exact
pin freezes one identity and never provider-shops. Chat degradation never
disables session, workflow, run, or
interaction inspection commands whose own capabilities remain available.

In both clients, exact `/quit` and `/exit` input detaches without changing the
daemon session or linked runs; the REPL retains `:quit` as a compatibility
alias, while `:close` durably closes before detaching. Ctrl-C clears the current
edit; arrow, Home/End, Backspace/Delete, and history navigation operate on
Unicode grapheme clusters. The full-screen TUI opens on a restrained chat canvas
with a highlighted operator prompt, assistant/notice hierarchy, compact live
activity context, and one bordered composer. A second Runs tab separates active
linked workflow runs from terminal history for the selected durable console.
Ctrl-] advances to Runs and Ctrl-[ returns to Chat; because terminals encode
Ctrl-[ and Escape identically, Escape also cycles backward and Ctrl-Q remains
the dedicated keyboard exit. Ctrl-T opens a floating theme picker; arrows or
j/k preview a palette live, Enter applies and persists it in
`~/.centurion/tui.json`, and Escape restores the prior palette. The shipped
catalog contains Darkened plus every upstream variation: Catppuccin Latte,
Frappé, Macchiato, and Mocha; Kanagawa Wave, Dragon, and Lotus; Rosé Pine main,
Moon, and Dawn; and Tokyo Night Night, Storm, Day, and Moon. The palettes are
mapped from the canonical RGB definitions in
[catppuccin/nvim](https://github.com/catppuccin/nvim),
[kanagawa.nvim](https://github.com/rebelot/kanagawa.nvim),
[rose-pine/neovim](https://github.com/rose-pine/neovim), and
[tokyonight.nvim](https://github.com/folke/tokyonight.nvim). Missing, malformed,
or unknown saved theme settings safely fall back to Darkened. Tab advances
completion and Shift-Tab reverses it. Authorized
sessions, linked runs, pending interaction identifiers, and daemon/turn status
remain visible without restoring a diagnostic sidebar. Ctrl-F/Ctrl-B move focus,
arrows select or scroll, Page Up/Down
scroll the transcript, Tab completes, and Enter selects/submits. Ctrl-P opens
the model picker; typing searches exact variants, Ctrl-V/Ctrl-N cycle provider
and state filters, Right Arrow opens details, Ctrl-D refreshes, Enter applies
Auto or an eligible exact pin, and Escape cancels. Disabled catalog rows remain
visible for explanation. The open picker reloads on durable catalog watch
revisions, and reconnect rehydrates daemon-owned selection. Ctrl-R and Ctrl-K
request resume and cancel for the selected linked run
only when the daemon catalog advertises those capabilities. Ctrl-L lists linked
runs, Ctrl-O shows the selected run, Ctrl-G follows it from sequence zero, and
Ctrl-U lists interactions. Enter on the run pane shows the selection; Enter on
the interaction pane prepares an answer for the selected pending interaction.
Every shortcut resolves its path and availability from the negotiated catalog
and fails locally with the required capability when degraded. Escape/Ctrl-Q
detach; Ctrl-C cancels the local TUI. All exits restore terminal and
alternate-screen modes.

Daemon-provided text is treated as untrusted terminal data. Control bytes,
invalid UTF-8, bidi controls, and oversized fields are escaped or bounded before
rendering. A client disconnect never closes the console, cancels a linked run,
or discards committed entries.

### Exit codes

Every CLI error path — service failures, the failed-precondition database
check, and usage/parse failures — maps through one documented, exhaustive
function (`centurion::cli::exit_code_for`, `src/cmd/cli/ingress.hpp`) onto:

| Code | Meaning                                             |
|:----:|------------------------------------------------------|
| 0    | Success                                               |
| 1    | Internal/unclassified failure                         |
| 2    | Invalid argument or usage                             |
| 3    | Not found                                             |
| 4    | Conflict or already-exists                            |
| 5    | Failed precondition (database missing/uninitialized) |

## Installed stack (`~/.centurion`)

The supported operator installation is a per-user, checkout-independent bundle
under `~/.centurion`. Install only from the clean committed revision you intend
to identify and retain:

```sh
git status --short                 # must print nothing
scripts/install.sh
export PATH="$HOME/.centurion/bin:$PATH"
```

The installer builds and tags the daemon image locally as
`centuriond:local-<git-sha>`, records its exact `sha256:...` image ID, builds
the host-appropriate CLI, and atomically selects
`~/.centurion/releases/<git-sha>`. The stable `~/.centurion/bin` symlink follows
the atomically selected release. The installer does not edit shell startup files. Add
`~/.centurion/bin` to your shell's persistent `PATH` configuration if
desired. On Linux the installed CLI and its pinned libraries come from the
container toolchain; on macOS the CLI is a native Homebrew LLVM/libc++ build.
Before selecting a release, installation proves that the final executable
exposes both `repl` and `tui` and that the exact recorded daemon image advertises
compiled console contract version 1. This is a packaging compatibility check;
live chat readiness still comes from `HealthService.Check` after startup.

The installed release is deliberately independent of its source checkout:
after installation, `centurion` and `centurion-stack` resolve all release
assets through `~/.centurion/current`. The installer itself must still be run
from the checkout whose committed revision is being installed. In this
repository workflow, merge or otherwise finalize the revision first, then run
`scripts/install.sh` from that clean revision; do not install a dirty review
diff under a commit-derived tag.

### Start, inspect, and authenticate

```sh
centurion-stack up
centurion-stack status
centurion-stack logs -f
centurion-stack down
```

Installed workspace deployment is owned exclusively by the stack launcher:

```sh
centurion-stack workspace add /canonical/absolute/project --name project
centurion-stack workspace remove <workspace-id>
```

The source must be an existing canonical real directory. The launcher serializes
changes under its ownership lock, stores atomic mapping/operation/outcome JSON in
`~/.centurion/workspaces` (`0700` directory and `0600` files), renders one exact
long-form read/write bind per root in stable workspace-ID order, and verifies the
fully resolved Compose JSON before changing the running daemon. It recreates only
`centuriond`, waits for health, and then performs the durable workspace RPC. A
repeated interrupted request resumes its journal; a failed request performs bounded
compensation to the prior mapping, daemon model, and registry state. Removal asks
the daemon to fence active selections/turns before changing a mount.
Mount visibility does not grant model authority; the only tool an eligible agent
snapshot may expose is `workspace.read_file.v1`, carrying the single model
capability `filesystem.workspace.read`. The stack commands and mapping lifecycle
are implemented. The daemon reconciles that one compiled definition and atomically
admits each workflow-owned agent session with either an immutable bounded read-tool
snapshot or an empty snapshot according to its selected owner grant. Provider tool
rendering, the bounded file-reader/model-tool runtime, durable restart reuse, and
isolated host-native/installed end-to-end coverage are implemented. Health
advertises `workspace.read_file.v1` and `filesystem.workspace.read` at `1` only
when `workspace.tools.enabled` is set — it defaults to `false` — and the runtime
probe finds the registry schema queryable and the compiled tool
definition reconciled at the binary's frozen digest; otherwise both keys are
absent. Advertising them tells a client what is on offer and grants nothing: a
turn's authority is still the durable workspace grant and its frozen tool
snapshot, and reads stay read-only. Direct
CLI installed-stack mutations fail with guidance to use
`centurion-stack workspace add/remove`. See
[ADR-0020](docs/adr/0020-durable-read-only-workspace-tool-boundary.md).

`up` verifies the selected release digests, the local daemon tag, its exact
recorded image ID, and an isolated Compose candidate before replacing or
starting the stable `centurion` project. `down` removes only containers and
the network. It does not remove provider login state, logs, installed releases,
`~/.centurion`, local images, or the `centurion_centuriond-db` volume.

Authenticate directly through CLIProxyAPI; Centurion never reads or copies raw
provider credentials:

```sh
centurion-stack auth codex
centurion-stack auth claude
centurion-stack auth antigravity
```

After completing the browser login, refresh the daemon-owned inventory from a
REPL or TUI before submitting chat:

```text
centurion> /models refresh
centurion> /models list
centurion> /models explain openai/gpt-5.4-mini
centurion> /models select auto
centurion> /help models.refresh
centurion> hello from the qualified route
```

The refresh result reports discovered, qualified, and unqualified counts plus
admission readiness without exposing credentials or raw provider errors. A
successful login alone does not grant model capability: CLIProxyAPI supplies
inventory, while Centurion's compiled registry and active SQLite generation
decide which exact routes may execute.

Each command prints the provider's browser URL. Login state persists as
owner-only files under `~/.centurion/cli-proxy-api/auth`, with proxy logs under
`~/.centurion/cli-proxy-api/logs` and operator configuration at
`~/.centurion/cli-proxy-api/config.yaml`. These paths survive ordinary
`up`/`down`, same-revision reinstall, and upgrades, so provider reauthentication
is not normally required. The existing `~/.centurion/config` and
`~/.centurion/token` paths remain the daemon/CLI compatibility surface; the
SQLite database remains in its Docker named volume.

The installer preserves an existing valid `config` and `token` byte-for-byte.
When absent, it atomically seeds `{}` and a cryptographically random 64-character
lowercase hexadecimal token with owner-only permissions. Malformed or unsafe
files stop installation instead of being replaced. The installed daemon receives
only those two file binds (`config` read-only and `token` read-write); the
combined directory and `cli-proxy-api/auth` are never mounted into `centuriond`.

Centurion owns one shared CLIProxyAPI for all of its project scopes. Its
host-loopback API is `127.0.0.1:18317`. It publishes no OAuth callback port
while serving, so independent projects can run their own isolated proxy stacks
concurrently. Override the API port explicitly when required:

```sh
CLIPROXYAPI_PORT=28317 centurion-stack up
```

There is one canonical installed Centurion Compose project per container
engine. `CENTURION_PORT=<port>` moves its host daemon endpoint for the current
invocation (and overrides `~/.centurion/config`); `CLIPROXYAPI_PORT=<port>`
moves the proxy API. Set both when their defaults collide with another local
stack. These overrides do not create a second installed Centurion project or a
second credential writer. Independent non-Centurion CLIProxyAPI stacks may run
concurrently on their own API ports because the long-lived Centurion proxy
publishes no OAuth callback port. Authentication for the same provider still
serializes on that provider's fixed callback port.

The launcher rejects a collision with the resolved daemon port before an
operational Compose command. During `centurion-stack auth`, it pauses the
canonical proxy, starts the pinned image once with only that provider's fixed
loopback callback port (`1455`, `54545`, or `51121`), and restores the proxy's
prior state on success, failure, or a handled signal. This avoids concurrent
writers against the persistent authentication tree. A simultaneous login for
the same provider in another stack still conflicts for that callback port.
The callback contract is verified specifically for
`eceasy/cli-proxy-api:v7.2.65`; `auth` rejects a different ambient
`CLIPROXYAPI_IMAGE` override before changing stack state. Such overrides remain
available to ordinary stack commands. Cleanup removes only the captured
one-shot container ID after its Compose and per-run ownership labels still
match. If that proof fails, the launcher leaves the one-shot and auth lock for
operator inspection instead of restoring a concurrent proxy writer.

### Reinstall, upgrade, and recovery

Run `scripts/install.sh` again from a clean committed checkout. A same-revision
reinstall verifies and reuses its immutable release and image. Installing a
new revision stages and validates a new release before atomically switching
`~/.centurion/current`; it preserves CLIProxyAPI state, daemon configuration,
and the bearer token.
Restart the stack afterward to select the newly recorded image:

```sh
scripts/install.sh
centurion-stack up
```

If a build or install is interrupted before selection, the previous
`~/.centurion/current` release remains selected. Re-run the installer from the
same clean checkout; it recovers stale staging work under its installation
lock. If startup reports an image/tag mismatch, do not retag over the recorded
release. Restore the release's recorded image or install a new committed
revision. The launcher fails before replacing a prior runnable stack when its
isolated candidate cannot be created, inspected, or cleaned up.

### Troubleshooting and recovery

| Symptom | Inspection and recovery |
|---|---|
| `centurion` cannot connect | Run `centurion-stack status`, then `centurion-stack logs centuriond`. Confirm `CENTURION_PORT` or the `port` in `~/.centurion/config` matches the published loopback port; rerun `centurion-stack up` after a config change. |
| A Unix/TLS `run` command cannot connect | Inspect `~/.centurion/client.json`: Unix targets must be canonical `unix:/absolute/socket-path` values; TLS requires a target and readable absolute trust-root, client-certificate, and private-key paths. Restart the daemon after changing `service-plane.json`, then run `centuriond --healthcheck` with the same configuration environment. |
| REPL/TUI fails on a gRPC profile | This is the current fail-closed boundary: the listeners do not register the unary ConsoleService surface. Use an explicit loopback profile for REPL/TUI; `run start`, `run show`, and `run watch` are the shipped gRPC client surface. |
| Chat says prerequisites or routing are unavailable | Confirm the proxy is running, finish `centurion-stack auth <provider>`, then run `/models refresh`. `/help` shows whether refresh and other commands are available. Provider failure does not prevent durable inspection. |
| Refresh discovers models but qualifies none | The discovered identity must exactly match one reviewed registry entry and its compiled adapter fixtures. Use `/models list` and `/models explain <provider>/<model>` to inspect row state. The supported chat set is `openai/gpt-5.4`, `openai/gpt-5.4-mini`, `openai/gpt-5.5`, `anthropic/claude-opus-4-6`, and `antigravity/gemini-3-flash`; unknown inventory remains non-executable evidence. |
| A selected model is unavailable | Inspect it with `/models explain <provider>/<model>`, authenticate or restore that exact provider route, and run `/models refresh`; or deliberately return to `/models select auto`. An unavailable pin stays durable and blocks chat rather than silently changing identity. |
| Startup reports a release digest, image-ID, or tag mismatch | Do not retag over the recorded release. Restore its recorded local image or install a new clean committed revision, then run `centurion-stack up`. |
| Provider authentication was interrupted | Re-run the same `centurion-stack auth <provider>` command. If ownership could not be proven, inspect the retained one-shot container and auth lock before removing anything; the launcher deliberately refuses uncertain cleanup. |
| A REPL/TUI disconnects | Reattach with `centurion repl --session <id>` or `centurion tui --session <id>`. Following resumes from committed cursors; disconnect does not close the console or cancel work. |
| A run remains paused or waiting | Inspect it with `/run show`, resume a controlled run with `/run resume`, or answer its pending item using `/interaction list pending` and `/interaction answer`. |
| Installation was interrupted | Re-run `scripts/install.sh` from the same clean checkout. Publication is serialized, stale staging state is recovered, and the previous release remains selected until validation succeeds. |
| State must be removed | Back it up first, stop the stack, and use the exact `purge-state` confirmation below. Ordinary down, reinstall, upgrade, and asset removal preserve credentials and the database volume. |

### Removal boundaries

There is intentionally no general uninstall command yet. Removing release
assets must not silently remove provider credentials or the durable database,
and deleting `~/.centurion` wholesale would destroy the authentication and log
tree. Until a guarded asset-only uninstaller is added, leave the small release
metadata in place or remove only reviewed immutable release paths after
`centurion-stack down`; always back up state first.

Destructive state removal is a separate, explicit operation. It deletes the
contents of the CLIProxyAPI authentication/log directories and the labeled
Centurion database volume, but preserves the proxy configuration and installed
release assets:

```sh
centurion-stack purge-state --confirm \
  'DELETE CENTURION AUTH LOGS AND DATABASE'
```

The exact confirmation is required. This cannot be undone and will require
provider reauthentication. It is not part of reinstall, upgrade, shutdown, or
future ordinary uninstall semantics.

The checkout-local `scripts/compose.sh` workflow below is a development stack,
not the installed stack. It builds from the source tree and stores proxy state
in Docker volumes; its paths, ports, and lifecycle commands are intentionally
separate from `~/.centurion` and `centurion-stack`.

The earlier unmerged review layout at `~/centurion` is not imported
automatically. If you created it manually, reconcile it explicitly rather than
copying provider state over a live `~/.centurion` installation.

## Development services

The development stack runs
[CLIProxyAPI](https://github.com/router-for-me/CLIProxyAPI) as the OpenAI-compatible
provider for `centuriond`:

```sh
scripts/compose.sh up -d
scripts/compose.sh logs -f centurion-cli-proxy-api
```

The API is available to the host-built daemon at `http://127.0.0.1:18317/v1`;
this host port is distinct from Pensum's CLIProxyAPI development port, `8317`.
Use the development API key `centurion-dev`. The daemon does not consume this
endpoint through the host mapping when containerized. In Compose, `centuriond`
instead uses `http://centurion-cli-proxy-api:8317/v1` and explicitly lists only
that service name in its trusted HTTP-hostname profile. Native/default
transports remain numeric-loopback-only and perform no DNS resolution.

Authenticate the proxy with whichever upstream provider is needed. For Codex:

```sh
scripts/compose.sh auth codex
```

The command prints a URL to finish the OAuth flow. Use
`scripts/compose.sh auth claude` or `scripts/compose.sh auth antigravity` for
the other providers. The launcher uses the same guarded one-shot lifecycle as
the installed stack and restores the development proxy to its prior state.
Credentials and logs live in named Docker volumes, so they survive stopping the
stack with `scripts/compose.sh down` and never enter the repository. To also
delete that local state, run `scripts/compose.sh down -v`.

The development stack uses the same dedicated `18317` API as the installed
stack and persistently publishes no OAuth callback ports. Set
`CLIPROXYAPI_PORT` when the API port itself must move.

### Host CLI: Linux container artifact vs. macOS native build

The container toolchain produces a Linux executable. On a Linux host, export it
through the opt-in mapped artifact directory with:

```sh
scripts/install-container-cli.sh
```

By default the bundle is written to `build/linux-cli` under the repository.
Set `CENTURION_LINUX_CLI_OUTPUT` to choose another output directory; relative
paths are resolved from the caller's working directory. The export container
runs with the invoking user's uid and gid, so the resulting `centurion` and
its adjacent pinned `lib/` runtime are host-owned and executable. Keep them
together when relocating the artifact. The wrapper
rejects non-Linux hosts before invoking Docker; do not copy or execute this
Linux artifact on macOS.

On macOS, keep using the pinned Homebrew LLVM/libc++ native build:

```sh
cmake --preset debug
cmake --build --preset debug --target centurion-cli
```

The `linux-cli` Compose profile is export plumbing, not part of the default
daemon stack and not the primary CLI UX inside a container.

The image defaults to the pinned `v7.2.65` release. Override the image or host
port when needed:

```sh
CLIPROXYAPI_IMAGE=eceasy/cli-proxy-api:latest \
CLIPROXYAPI_PORT=28317 scripts/compose.sh up -d
```

### Configuration and credentials (`~/.centurion/`)

`~/.centurion/` is the host-side configuration and credential directory
(ADR-0003; GAP-011/GAP-019), implemented by the `centurion::config` module
(`src/lib/config/`, shared by the daemon and the CLI so both link one definition
of the layout and the discovery mechanism). It is a public surface that stays
compatible thereafter, and holds five entries:

| Path                    | Contents                                                                 | Written by |
|--------------------------|---------------------------------------------------------------------------|------------|
| `~/.centurion/config`    | A JSON object of settings. The daemon accepts `port` (1-65535), `database`, `migrations`, `listen`, `max_activities`, and `max_workflows` — each also overridable by the matching `CENTURION_<KEY>` environment variable and its CLI flag — plus `idle_grace` and the nested `workspace.tools.*` keys below, which have an environment override but no flag. Those are the keys of the schema declared in its composition root. The CLI reads only `port`. Absent → built-in defaults apply; malformed JSON, an invalid value, or (for the daemon) an unknown key is a hard error, never a silent fallback. The resulting diagnostic names at most a declared key and never the file's path, its contents, or the rejected value. | The operator (optional) |
| `~/.centurion/client.json` | Optional closed version-1 CLI/TUI endpoint profile. `transport` is `loopback`, `unix`, or `tls`; Unix accepts only a canonical `unix:/absolute/socket-path` target and otherwise uses the absolute `centuriond-v1.sock` path beneath this configuration root's `runtime/`, so insecure profiles cannot name network authorities. TLS requires a target plus absolute readable `trust_roots`, client `certificate`, and client `private_key` references. `deadline_ms` is bounded to 1–300000. Absence preserves loopback compatibility. Run start/show/watch use configured Unix or mutual-TLS gRPC with deadlines, cancellation, and progress-aware cursor resumption. REPL/TUI fail closed on gRPC until those listeners expose their required unary ConsoleService operations. `ArtifactService` is a daemon-served surface only; the CLI carries no client-side artifact surface on any transport. The client never substitutes local execution or filesystem authority. | The operator (optional) |
| `~/.centurion/token`     | The daemon's loopback bearer token: 64 lowercase hex characters, owner-only (`0600`) permissions. | The daemon on native first use; the installed-stack installer seeds the same format before creating its file bind (question 814) |
| `~/.centurion/service-plane.json` | Optional closed version-1 JSON policy validated and frozen at daemon invocation assembly. Absence admits only the owner-local Unix policy, reserving a socket path beneath `~/.centurion/runtime/`; remote TLS stays off. Enabling remote access requires an explicit bind, real readable trust-root/certificate files, an owner-only private key, and exact 64-character lowercase SHA-256 leaf-fingerprint mappings to principal/scopes. Unknown or duplicate fields, unsafe references, and inconsistent or excessive limits fail startup. | The operator (optional) |
| `~/.centurion/runtime/` | Owner-only (`0700`) runtime directory containing the instance-local Unix gRPC socket. | The daemon |

A native `centurion`/`centuriond` run creates `~/.centurion/` itself with
owner-only (`0700`) permissions the first time it needs it. For the
containerized daemon, `scripts/compose.sh` creates it before Compose resolves
the bind mount:

```sh
mkdir -p ~/.centurion && chmod 700 ~/.centurion
```

The service-plane file is restart-bound: it is read once during invocation
assembly, so changes become authoritative only after a controlled daemon
restart. A structured launcher-projection helper renders the validated
configuration as literal environment and read-only-file records for future
launcher integrations; no API renders those values into shell command text.

**Endpoint discovery.** The daemon's loopback TCP port (consumed starting in
M4's transport slice) resolves in this precedence order, each level
overriding the last: the well-known built-in default (`47932`) < the `port`
value in `~/.centurion/config` < the `CENTURION_PORT` environment variable <
the `--listen-port` flag. This is the GAP-011 precedence order (`built-in <
system < user < project < invocation`) narrowed to the concrete tiers defined
so far — `~/.centurion/config` is the "user" tier; no "system" or "project"
tier is defined for Centurion configuration yet. The daemon applies the same
tiering to every key in its configuration schema; the CLI resolves `port`
through `centurion::config::resolve_endpoint_port` (no flag tier).

**Host retirement policy.** `idle_grace` is how long a host stays alive after it
becomes safely idle before retiring itself: a duration with a required unit
suffix (`"2000ms"`, `"60s"`), defaulting to 60 seconds and bounded at 24 hours.
Zero is a valid setting and is not a way to abandon live work — retirement is a
conjunction and the grace is its last term, so a host with runnable work, an
armed timer or a live integration hold stays up whatever the grace says.

It is the daemon's one *runtime-policy* key, and it resolves twice: through the
same GAP-011 tiers as every key above, and then through
`centurion::runtime_policy`'s own closed eleven-key set, whose spelling it
reuses. The file tier maps onto that resolver's `profile` tier and the
environment tier onto its `invocation` tier; an unset key contributes nothing,
so the compiled default resolves with `defaults` provenance and stays
distinguishable from the same value written down. `idle_grace_ms` is the field
name the policy *snapshot* renders the resolved value under, not a
configuration key: setting it is an unknown key and fails startup.

The daemon reports what it resolved before any run exists, so the value, its
provenance, and the resulting effective-configuration fingerprint are readable
from a startup log alone:

```text
centuriond effective configuration: fingerprint 3f2a…, idle_grace 2000ms (provenance profile)
```

That fingerprint is part of the host identity comparison. Two daemons over one
database contend for a single lock by design, and a second daemon whose
configured policy differs from the running one is refused `incompatible` with
exit 1 rather than joining it — so changing this key takes effect on a restart
of the host that owns the identity, not by starting another beside it.

**Workspace-tool configuration.** Version 1 freezes defaults of a 4 KiB
canonical relative path, 256 KiB read, 384 KiB serialized result, eight
sequential calls, eight model continuations, a ten-second read deadline, and a
one-second blocking-queue admission timeout into the compiled
`workspace.read_file.v1` definition and each admitted agent snapshot. Policy
may lower but cannot raise them for an admitted session, and the configuration
schema enforces the same rule at startup: a value above the compiled ceiling,
at or below zero, or of the wrong type fails the daemon closed rather than
being rejected later by the store.

| Key | Default | Reload class |
|---|---|---|
| `workspace.tools.enabled` | `false` | startup-only |
| `workspace.tools.read.max_path_bytes` | `4096` | snapshotted |
| `workspace.tools.read.max_read_bytes` | `262144` | snapshotted |
| `workspace.tools.read.max_result_bytes` | `393216` | snapshotted |
| `workspace.tools.read.max_sequential_calls_per_turn` | `8` | snapshotted |
| `workspace.tools.read.max_continuations_per_turn` | `8` | snapshotted |
| `workspace.tools.read.deadline_ms` | `10000` | snapshotted |
| `workspace.tools.read.blocking_queue_admission_ms` | `1000` | snapshotted |

`workspace.tools.enabled` governs **advertisement**, not authority. Left at its
`false` default the daemon's health map carries no `workspace.read_file.v1` and
no `filesystem.workspace.read` key, so a client fails closed on both. Set
`true`, the daemon advertises them — and only then, only while the compiled
tool definition is reconciled at its exact frozen digest, and only to an
authenticated caller on a same-host owner transport. One shared bearer token
means every authenticated loopback caller resolves to the same principal, so
this last condition does not yet distinguish operators from one another. It
grants no model capability either way: what a turn may actually call remains
gated by the
durable owner grant and the frozen per-turn snapshot.

These keys nest in `~/.centurion/config`
(`{"workspace":{"tools":{"read":{"max_read_bytes":65536}}}}`) and each has a
derived `CENTURION_WORKSPACE_TOOLS_*` environment override; no CLI flag is
declared for them, so the invocation tier is unused on this surface. The reload
class is the GAP-011 declaration of when a new value may bind, and its two
halves rest on different footing. Snapshotted binding already holds: admission
freezes the resolved limits into the session's tool snapshot, and the turn's
read ceilings and its per-turn call and continuation budgets are then taken
from that frozen copy, so a turn already admitted never picks up a different
value. That is why these keys are snapshotted rather than reloadable. Only the
startup-only guarantee is still just a declaration: the daemon has no reload
path, so nothing re-resolves configuration to check a startup-only key
against — and, for the same reason, a snapshotted key's new value can today
reach an admission only across a restart.

`enabled` is resolved, validated, and frozen for the invocation like every
other key here. Its consumer is the capability seam described above: it gates
whether `workspace.read_file.v1` and `filesystem.workspace.read` appear in the
health map at all, and nothing else reads it. It is not a kill switch — it
governs advertisement, not authority — so leaving it at its `false` default
withholds both keys from clients but does **not** disable the read-only
workspace read-tool runtime that already exists behind them.

For the Compose stack, `scripts/compose.sh` validates that same JSON and
precedence before invoking Docker. The resolved value is the host-loopback
published port and therefore the endpoint discovered by the host CLI. Per
ADR-0004, the daemon listener, in-container healthcheck, and Docker target
remain fixed at `47932` inside the container namespace; Docker translates the
resolved host port to that target. This keeps a non-default config-file port
fully functional without asking Compose to parse JSON. Ambiguous duplicate
`"port"` keys and invalid values fail before Docker is invoked. The launcher
uses Python 3's JSON decoder; `python3` is therefore a launcher prerequisite.
After changing the config-file port, run `scripts/compose.sh up -d centuriond`
to recreate the published-port rule before invoking the host CLI.

**Containerized daemon.** `compose.yaml` bind-mounts `~/.centurion/`
read-write at `/home/centurion/.centurion`. Use `scripts/compose.sh` for daemon
stack operations. On Linux it supplies the invoking user's numeric UID/GID;
the entrypoint performs bounded named-volume initialization and then runs the
daemon and healthcheck without root privileges. A daemon-created `0600` token
therefore remains readable by the same host user. On macOS, Docker Desktop
virtualizes bind ownership, so the launcher uses a fixed unprivileged Linux
identity instead of treating macOS account IDs as Linux ownership.

The entrypoint can narrowly repair a valid legacy root-owned `0600` token. It
rejects symlinks, unsafe token modes, unexpected database-volume files, and
other ownership mismatches with a host-side repair diagnostic rather than
recursively changing the bind mount. Direct `docker compose up` is unsupported
for the daemon unless the three `CENTURION_HOST_*` identity variables are
supplied correctly; Compose cannot portably derive them. A direct invocation
using a non-default endpoint must also supply the already-resolved
`CENTURION_PUBLISHED_PORT`; `CENTURION_PORT` remains the public precedence input
used by the supported launcher and native CLI/daemon. See accepted ADR-0006.
`scripts/check-config-bind-mount.sh` proves live edits and restart visibility;
`scripts/check-container-runtime-identity.sh` covers the non-root process,
token, healthcheck, and database-volume restart contract; and
`scripts/check-compose-port-override.sh` proves a non-default config port with
real authenticated host-CLI `StartRun`/`GetRun` traffic.

**Durable data access.** The SQLite database lives only in the daemon-owned
`centuriond-db` named Docker volume — never a host bind mount, because WAL
shared-memory coordination does not survive Docker Desktop's virtiofs
boundary (ADR-0003). `scripts/check-compose-db-not-bind-mounted.sh` asserts
this against `compose.yaml` so a regression is caught instead of silently
shipped. There is no supported host file path to the live database: host
access to durable run history goes only through the `centurion.v1` service
API. Dedicated backup/export commands are future GAP-014 work and do not
exist yet.

**Retention of future tool results.** A successful workspace read will persist
the exact canonical bytes needed for continuation, not merely a digest or
redacted summary. Logs and projections remain redacted, but replay-required
results cannot be implicitly pruned while referenced by a live run/session,
replay lineage, export, or audit hold. Removal is limited to the explicit
archive/retention lifecycle, which is also future work; there are currently no
workspace-tool result rows or retention command to operate on them.

## Design documents

- [Direction](docs/direction.md): what Centurion is for, repository roles, and
  design decisions (canonical).
- [Substrate roadmap](docs/substrate-roadmap.md): the ordered delivery slice.
- [SQLite data model](docs/data-model.md): the schema on `main`.
- [centurion-engine](https://github.com/locumipsum/centurion-engine): the
  workflow engine Centurion consumes.

Superseded on 2026-12-05 and kept as history:
[product specification](docs/product-spec.md),
[technical specification](docs/tech-spec.md),
[implementation roadmap](docs/roadmap.md),
[design gap analysis](docs/gap-analysis.md).

The daemon-private application boundary accepts generated `centurion.v1`
Protobuf run messages and supports idempotent run creation, durable lookup, and
cursor-based event replay. The CLI reaches that boundary only through its
authenticated socket transport adapter.

## Dependencies

Third-party libraries are vendored under `vendor/` as pinned, integrity-checked
release archives and managed by [CPM](https://github.com/cpm-cmake/CPM.cmake).
They are committed to the repo, so builds are hermetic — no network access is
needed once vendored.

| Library                                                | Version    | Purpose          |
|--------------------------------------------------------|------------|------------------|
| [spdlog](https://github.com/gabime/spdlog)             | 1.17.0     | Logging          |
| [simdjson](https://github.com/simdjson/simdjson)       | 4.6.4      | JSON parsing     |
| [SQLite](https://sqlite.org)                           | 3.53.3     | Durable store    |
| [Lua](https://www.lua.org)                            | 5.5.0      | Workflow language |
| [libuv](https://libuv.org)                            | 1.52.1     | Event backend    |
| [libcurl](https://curl.se/libcurl/)                    | 8.21.0     | HTTP transport   |
| [FTXUI](https://github.com/ArthurSonzogni/FTXUI)       | 7.0.0      | Terminal UI      |
| [Catch2](https://github.com/catchorg/Catch2)           | 3.15.0     | Testing          |
| [Abseil](https://github.com/abseil/abseil-cpp)         | 20250512.1 | Protobuf support |
| [Protocol Buffers](https://github.com/protocolbuffers/protobuf) | 35.1 | Service contracts |
| [gRPC](https://github.com/grpc/grpc)                   | 1.82.1     | Daemon RPC transport |
| [Botan](https://botan.randombit.net)                   | 3.12.0     | Cryptographic primitives |
| [uuidv7-h](https://github.com/LiosK/uuidv7-h)          | 0.1.6      | UUIDv7 generation |
| [etc](https://github.com/locumipsum/etc)               | 0.2.0      | Foundation modules |

etc is a private repository; vendoring or upgrading it requires an authorized
GitHub token (`GITHUB_TOKEN=$(gh auth token) cmake --preset debug`). Ordinary
builds read the committed `vendor/etc` tree and need no token (ADR-0028).

gRPC reuses the Abseil and Protobuf above rather than building a second copy,
and brings its own transitive dependencies — c-ares, re2, zlib, and BoringSSL
(its TLS stack) — pinned to the commits gRPC 1.82.1 is tested against. Because
the gRPC source archive carries none of its git submodules, those four are
vendored as separate committed archives and its proto-only submodules
(googleapis, xds, envoy-api, protoc-gen-validate, cel-spec) are committed under
`vendor/grpc/*/third_party/`, so builds stay hermetic (ADR-0032, ADR-0027).

Botan is vendored as its pristine release archive; a minimized amalgamation
(SHA-256/384, base64, hex, system CSPRNG only) is generated from it at
configure time by upstream's `configure.py` (Python 3, already required by the
toolchain) and compiled as a static library. Both libraries are consumed
exclusively through the `centurion::crypto` module — no other target may use
them directly (ADR-0024).

Declarations live in [`cmake/dependencies.cmake`](cmake/dependencies.cmake). To
add one, append a `CPMAddPackage(NAME ... URL ... URL_HASH SHA256=...)` block,
configure once to populate `vendor/`, then commit the new `vendor/` subtree.

## Tests

After configuring and building a preset, run its tests with:

```sh
ctest --preset debug
```

Validate the complete installed-distribution contract separately. This uses
synthetic home/install roots and isolated engine fixtures; it does not install
to or purge the invoking user's real `~/.centurion` state:

```sh
scripts/check-installed-stack.sh
```

For a release candidate, run the credential-free release matrix:

```sh
scripts/check-release-matrix.sh
```

It runs the debug, unsuppressed ASan/UBSan, and release preset tests before
Doxygen, the host-native model-picker gate, installed-stack, and pinned Linux
container build/test/install gates. The deterministic CLIProxyAPI-compatible
fake supports exact multi-provider catalogs and scripted responses,
fragmentation/disconnects,
bounded generated responses, catalog sequences, and request-ledger inspection.
The installed interactive scenarios use the real installer and Compose
topology to cover model commands and picker refresh, Auto availability
fallback, unavailable-pin blocking, restart/reattach, workflow-selection
isolation, and persistent synthetic state. They never open the canonical
provider auth tree, invoke browser authentication, or spend provider quota.

A paid-provider smoke is intentionally manual and opt-in. Run it only after
explicitly choosing an authenticated provider account and accepting its cost:

```sh
centurion-stack up
centurion-stack auth codex       # or claude / antigravity; completes browser login
centurion repl
# then enter: /models refresh
# then enter one ordinary chat message and detach with /quit
```

This is not a CI gate. Record the selected provider/model, time, and redacted
outcome separately; never copy OAuth files, bearer tokens, prompts, or raw
provider responses into test logs.

Catch2 cases are discovered individually by CTest. The store suite exercises
reversible migrations, idempotency, checksum validation, sequence and pair
validation, atomic run/event commits, optimistic concurrency, legal workflow
state transitions, activity leases and generation fencing, effect-aware lease
recovery, durable retry restoration, cancellation fencing, and close/reopen
recovery. Daemon service tests exercise Protobuf idempotency, cursor replay, and
the loopback server adapter for workflow and activity events. Coroutine tests verify deferred resumption,
typed child results, cancellation propagation, observed exceptions, and frame
lifetime under structured ownership. Timer cases use deterministic monotonic
time to cover elapsed deadlines, cancellation races, and scope destruction;
real-time cases verify serialized event-thread affinity and timer cancellation.
Activity-worker cases exercise registry ownership, lease heartbeats, fenced
success, durable transient retry, unregistered-type failure, and shutdown into
lease recovery. Supervisor cases cover bounded admission, retry-to-success
polling, expired-lease startup recovery, and graceful drain. Daemon integration
tests cover startup migration, one-pass durable activity execution, and
in-process cancellation of continuous mode. Recovery cases verify non-terminal
run discovery, durable resume counts, automatic interruption recovery, and
preservation of manual and user-waiting policy.
Workflow-worker cases cover evaluator compatibility, durable claim/completion,
atomic command scheduling, duplicate suppression, and recoverable structured
shutdown. Replay cases compare the evaluator's ordered command trace against
the immutable activity contract and reject mismatches without creating a new
effect. The daemon suite includes uninterrupted and post-command-restart
multi-step workflow paths.
Lua sandbox cases cover JSON completion, unavailable OS capabilities,
instruction and memory ceilings, invalid results, and daemon execution of a
persisted Lua definition.
Config cases cover `~/.centurion/` layout resolution (from an explicit
directory and from `$HOME`), owner-only directory/token permissions and
idempotent creation, config-file precedence (absent file → built-in defaults,
valid/malformed/out-of-range values), and endpoint-port precedence across the
built-in default, config file, and `CENTURION_PORT` environment override,
each level overriding the last. The compose-level bind-mount and
named-volume guarantees are verified separately by
`scripts/check-config-bind-mount.sh`, `scripts/check-container-runtime-identity.sh`,
`scripts/check-compose-port-override.sh`, and
`scripts/check-compose-db-not-bind-mounted.sh` (see "Configuration and
credentials" above), since they require a running Docker stack rather than
CTest.
