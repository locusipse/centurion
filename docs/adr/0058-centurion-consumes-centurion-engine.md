# 0058 — Centurion consumes centurion-engine; the old daemon's code retires and `centuriond` is rebuilt on the engine

- Status: accepted
- Date: 2026-12-05
- Author: Claude Code agent, substrate roadmap step 1
- Accepted-by: the owner (human operator)
- Accepted-on: 2026-12-05
- Ratification: independent
- Ratification-evidence: centurion pull request #26 — the owner chose option 2 (fresh start) over the two alternatives, and confirmed that no existing Centurion database needs its data kept. Before merge, the owner amended it the same day: `centuriond` is rebuilt on the engine (decision 7), with the on-demand daemon and idle cooldown kept, and no gRPC.

## Context

[direction.md](../direction.md) re-scopes Centurion as an agent-facing harness
substrate: agent loops are Lua workflows on
[centurion-engine](https://github.com/locumipsum/centurion-engine), and model
calls and tools are native activities. The first step of the
[substrate roadmap](../substrate-roadmap.md) is for Centurion to consume the
engine (engine
[extraction plan](https://github.com/locumipsum/centurion-engine/blob/master/docs/extraction-plan.md)
phase P5). Every later step builds on it.

What `main` holds today (`caaaf296`) is the previous product:

- a daemon (`centuriond`), a console CLI (`centurion`) and a TUI, with a
  `centurion.v1` gRPC contract;
- an embedded copy of the engine modules (`store`, `workflow`, `lua`,
  `activity`, `extension`, `async`, `notify`, `crypto`, `identity`), from
  which the engine was extracted;
- 28 migrations that mix core tables with the console's and daemon's own.

The extraction plan's P5 assumes all of that is kept and moved onto the
engine. Centurion's store would keep its non-core repositories (most of
`src/lib/store`, about 25k lines). A baseline migration would mark the
engine's tables as present in existing databases, with backfills of
`engine_requests` and `run_owners`. The daemon (`daemon_service`, about
20k lines) would be rewired onto the engine's API. The engine has moved
on since the extraction (ADR-0007 to ADR-0024, its own migrations 0001 to
0007), so the embedded copy has drifted from it.

direction.md leaves open how much of the daemon, gRPC transport and console
stays. That question decides P5's size, so this ADR answers it.

Facts that bear on it:

- **Roadmap steps 2 to 4 don't need a daemon.** They need a model-call
  activity, a tool-call activity and a Lua loop, and the engine runs
  in-process against one SQLite file, as impulsor's `impulsor` binary does.
  A daemon matters from the TUI on (step 5), which watches a running loop.
- **The daemon's lifecycle is worth keeping; its code isn't.** The on-demand
  daemon a CLI spawns and that retires when idle
  ([ADR-0049](0049-on-demand-shared-host-ownership.md),
  [ADR-0050](0050-host-retirement-and-admission-drain-serialization.md),
  [ADR-0053](0053-daemon-composed-host-lifecycle.md)) is how the owner wants
  to use Centurion. Its implementation sits on the embedded engine and gRPC.
- **No database needs migrating.** The daemon's database defaults to a
  relative `centurion.db`. The last installed release on the owner's machine
  is from 2026-07-17, and there is no database under `~/.centurion`. The
  owner confirmed that no Centurion database needs its data kept.
- **The two dependency sets overlap.** Centurion vendors sqlite, lua, botan,
  uuidv7, and abseil and re2 for gRPC. The engine vendors the same libraries
  at its own pins, so one binary can't link both sets. Keeping gRPC means
  making gRPC build against the engine's abseil and re2.
- **The toolchains differ.** Centurion builds C++23 with Homebrew LLVM and
  CMake 4.3, and its foundation is `etc` (ADR-0028). The engine needs C++26,
  LLVM clang 23+ and CMake 4.5, and replaced `etc` with its own `error`,
  `json`, `log` and `cli` modules over public libraries. Clang won't import
  modules built for another standard.
- **impulsor already consumes the engine.** It is laid out like the engine,
  pins it as the `extern/centurion-engine` submodule, and builds its
  binary on `centurion_engine::cli` and `centurion_engine::runtime`.

## Options

1. **Port the old product onto the engine.** This is P5 as written. It keeps
   the daemon, console, TUI and gRPC, and needs a schema baseline with
   backfills, a rewired daemon and a gRPC build on the engine's abseil and
   re2. It is the largest option, and it serves a product direction.md has
   replaced.
2. **Start the substrate on the engine and retire the old product.** Tag
   the old tree, remove it from `main`, and build Centurion fresh on the
   engine, laid out like impulsor. Carry designs over, not code. There is no
   schema migration, because there is no data to keep.
3. **Build the substrate beside the old product.** Keep the daemon building
   on its embedded engine until it is removed later. This keeps two copies
   of the engine in one build, two dependency sets (which must stay in
   separate binaries) and two toolchains, with the drift growing meanwhile.

## Decision

Adopt option 2.

1. **The old product's code retires.** Before anything is removed, tag
   `main` as `legacy/daemon-final`. Then remove from `main` the daemon's
   code, the console CLI, the TUI, the `centurion.v1` contract and gRPC, the
   embedded engine modules, the migrations, their tests, and the vendored
   packages only they use. The tag keeps the code readable. Accepted ADRs stay as the record;
   docs that describe only removed code move to `docs/legacy/`.
2. **What carries over is design, not code.** This includes the tool
   definition shape, the capability vocabulary and handle-based containment
   ([ADR-0020](0020-durable-read-only-workspace-tool-boundary.md),
   [ADR-0040](0040-capability-gated-workspace-mutation-and-contained-execution.md)),
   and failing closed on unprovable effects. Code from the tag comes back
   only when a roadmap step needs it, rewritten onto the engine's libraries.
3. **The engine is a git submodule** at `extern/centurion-engine`, pinned
   to an engine commit, as in impulsor. This is a recorded exception to
   Centurion's vendoring convention, for the first-party engine only. The
   engine has no releases, and features land there first and are used here
   next (engine-first), so a commit pin fits better than a release archive.
   Third-party packages stay CPM release archives under `vendor/`.
4. **One dependency set.** Libraries the engine vendors (sqlite, lua, botan,
   uuidv7, abseil, re2, CLI11, glaze, quill, Catch2) come from the engine's
   targets. Centurion declares only what the engine doesn't have.
5. **The engine's toolchain and foundation.** C++26, LLVM clang 23+ and
   CMake 4.5, through the engine's toolchain file and presets (`debug`,
   `asan`, `tsan`, `release`). The engine's `error`, `json`, `log` and `cli`
   modules replace `etc`, so ADR-0028 no longer applies to new code. C++
   conventions follow the engine's
   [conventions](https://github.com/locumipsum/centurion-engine/blob/master/docs/conventions/README.md).
   Centurion's own C++ style guide, which governed the removed code, moves to
   `docs/legacy/` with the other retired docs.
6. **The first binary is `centurion`.** It is built on the engine's runtime
   and CLI, with Centurion's activities registered on the extension
   registry. At P5 it has no activities of its own. A test registers a stub
   activity and runs a Lua workflow through it to completion. Roadmap step 2
   adds the first real one.
7. **`centuriond` is rebuilt on the engine.** It is the engine's daemon
   ([engine ADR-0014](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0014-shared-engine-daemon.md))
   composed with Centurion's activities, so it is the single owner of run
   evaluation for one database. A Centurion loop runs in one of three ways:
   - **in-process,** directly in the `centurion` CLI (`--local`), with no
     daemon;
   - **on demand:** the CLI starts `centuriond` when none is running, joins
     it, and the daemon retires after an idle cooldown, as before;
   - **long-running:** `centuriond` started explicitly, kept up until it is
     stopped.

   **No gRPC.** Callers reach the daemon over the engine's protocol: a Unix
   socket, owner-only, with length-prefixed JSON frames (ADR-0014). Any new
   socket communication uses that protocol, extended in the engine.
   **Engine first.** The transport and the on-demand lifecycle (exclusive
   startup, join, stale-endpoint recovery, idle retirement) are generic, so
   they land in the engine, where media-vault can use them too. The old
   ADR-0049, ADR-0050, ADR-0051 and ADR-0053 are the design reference. The
   engine needs an ADR for the on-demand lifecycle; ADR-0014 covers the
   transport. `centuriond` comes after both, in its own roadmap step, and
   isn't part of P5.

### Exit criteria for P5

- `make test-all` and `make test PRESET=asan` pass, with the engine at a
  pinned commit.
- `centurion` runs a bundle and a script through the engine's commands.
- A test runs a Lua workflow that calls a Centurion-registered activity.
- direction.md, the substrate roadmap and the engine's extraction plan say
  so.

## Consequences

- direction.md's open question about the daemon is answered: the old
  daemon's code, the gRPC transport and the console do not stay, and
  `centuriond` is rebuilt on the engine with the same three ways to run.
  Following the direction-first rule, direction.md changes before the other
  docs.
- The schema baseline, backfills and store split for Centurion in the
  extraction plan's P5 are dropped.
- Centurion's later tables (tool ledger, eval records) become a consumer
  migration series in the engine's database file, as impulsor's are (engine
  ADR-0005, gap G6). Each one needs its own ADR when it is introduced.
- Engine [ADR-0014](https://github.com/locumipsum/centurion-engine/blob/master/docs/adr/0014-shared-engine-daemon.md)
  (shared engine daemon; accepted, no code) holds: `centuriond` is the
  Centurion-side daemon it describes, built with `transport::serve` from
  Centurion's own binary. Its context still describes the old `centuriond`
  with gRPC; the engine updates that when it builds the transport.
- The run-event stream is served by `centuriond`, through the engine's
  `run.follow`. The TUI (roadmap step 5) is a client of it.
- Between this change and the rebuilt `centuriond`, Centurion runs only
  in-process. The console and the old TUI are gone; the new TUI is step 5.
- Centurion ADRs 0001 to 0057 that govern removed code stay accepted as
  history. The ADR index says which decisions still apply.
- Centurion's guide (`CLAUDE.md`), README and build docs are rewritten for
  the new layout in the same change as the code.

## Plan

Each item is one pull request, in order.

1. **Ratify this ADR, and update direction.md** (the daemon question, the
   status table) and the substrate roadmap.
2. **Engine:** rewrite the extraction plan's P5 row to match, and flag
   ADR-0014 for the engine owner.
3. **Retire the old product:** tag `legacy/daemon-final`, remove the code,
   migrations, tests, vendored packages and docs listed above, and move the
   remaining docs to `docs/legacy/`.
4. **The skeleton:** the engine submodule, the toolchain and presets,
   `Makefile` gates, cmake helpers and the architecture check, laid out like
   impulsor. Also the `centurion` binary and the stub-activity test, and
   the rewritten `CLAUDE.md` and README.
5. **Close P5:** flip roadmap step 1 and direction.md's status row to Done,
   and mark P5 done in the engine's extraction plan.

## References

- Old lifecycle design: [ADR-0049](0049-on-demand-shared-host-ownership.md),
  [ADR-0050](0050-host-retirement-and-admission-drain-serialization.md),
  [ADR-0051](0051-bounded-shutdown-and-the-independent-force-deadline.md),
  [ADR-0053](0053-daemon-composed-host-lifecycle.md).

- [direction.md](../direction.md): open questions, implementation status.
- [substrate-roadmap.md](../substrate-roadmap.md): step 1.
- Engine [extraction plan](https://github.com/locumipsum/centurion-engine/blob/master/docs/extraction-plan.md):
  3.3 (schema split), P5, risks.
- impulsor's [engine pin](https://github.com/locumipsum/impulsor/blob/main/docs/engine.md):
  how a consumer pins and builds on the engine.
- [ADR-0028](0028-adopt-etc-foundation-modules.md): `etc`, which new code no longer
  uses.
