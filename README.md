# Centurion

![A Roman aqueduct spans a river valley above a marching column.](images/banner.webp)

An agent-facing harness substrate: the building blocks a person or an agent
uses to construct, run, watch and evaluate agent loops. Loops are Lua workflows
on [centurion-engine](https://github.com/locusipse/centurion-engine); model
calls and tools are activities, which may be Lua over native capabilities
implemented here. The owning product is Centurion, in the products repository
([centurion/prd.md](https://github.com/locusipse/products/blob/main/centurion/prd.md),
private).

## Status

Status (2026-12-09), from [the spec's implementation status](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md#implementation-status):

- Works: the `centurion` command runs Lua bundles and scripts through the
  engine's command families with Centurion's activities registered, plus
  `version` and `run watch`. Registered activities are the agent activity,
  `centurion.agent@1` (headless Claude Code in a run's worktree) and
  `centurion.agent@2` (Claude Code or Codex, with commands under the grant),
  tested offline against a fake `claude` and a fake `codex` (their live
  checks have not been run), and
  `centurion.check@1` over the `process.exec` and `clock` capabilities
  (no replay substitute, no resource ceilings, no contained execution).
- Partial: the session capability over the Impulsor library is exercised
  offline, and one authenticated Codex exec qualification has passed; the
  full four-profile Colours acceptance is open. The local TUI and Explorer
  read run history; general pushed activity progress is planned.
- Built in change P-165, tested offline: model-call metrics
  (`centurion run metrics`), replay from recordings (`centurion recording
  export`) and Lua evals (`centurion eval`). An observed live run on
  2026-12-15 passed the turn eval on Claude Code and Codex; two example evals
  failed live on open findings.
- Not built: model calls as Lua activities with the content-block format,
  the Codex and Anthropic API backends, write and exec tools in a sandbox, the Lua loop framework, `centuriond` on the
  engine, and the PR triage and build loops.

The previous product's code, the old `centuriond` with its console, TUI and
gRPC contract, is at the tag `legacy/daemon-final`; its docs are in
[docs/legacy/](docs/legacy/).

## Getting started

Centurion needs LLVM clang 23+ with its libc++ modules, CMake 4.5+ and Ninja.
The default arm64 macOS build also needs Zig 0.17.1 for Impulsor. See the
[engine toolchain guide](https://github.com/locusipse/centurion-engine/blob/main/docs/toolchain.md)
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

## Documentation

| Document | What it covers |
|---|---|
| [Spec](https://github.com/locusipse/products/blob/main/centurion/specs/spec.md) | What Centurion does and what is built |
| [Architecture](https://github.com/locusipse/products/blob/main/centurion/architecture/architecture.md) | How it is built |
| [Construction plan](docs/substrate-roadmap.md) | What each next step builds |
| [Decisions](https://github.com/locusipse/products/blob/main/centurion/adrs/README.md) | Why choices were made |
| [Engine dependency](docs/engine.md) | The engine pin and how it builds |
| [Impulsor](docs/impulsor.md) | The Impulsor session library pin, platform option and fixture test |
| [Author a workflow from a spec](docs/guides/author-a-workflow.md) | The authoring skill and agent, and installing the plugin |
| [Watch a run](docs/guides/watch-a-run.md) | `run watch`, live terminals and Explorer on a local run |
| [Comment on a spec a run waits on](docs/guides/comment-on-a-spec.md) | `centurion annotate` at a delivery run's spec gate |
| [Centurion's store](docs/guides/centurions-store.md) | The store file, its activities, `plan`, `pr`, `review`, `request show` and `run metrics` |
| [Write an eval](docs/guides/write-an-eval.md) | `centurion eval`: cases, scorers, recordings, replayed and live runs |
| [Run Codex exec through Impulsor](docs/guides/codex-exec.md) | The authenticated Codex exec and interactive qualifications |
| [Run the agent activity](docs/guides/agent-activity.md) | Granting, running, inspecting and cleaning up `centurion.agent@1` and `@2`: Claude Code, Codex and commands |
| [Link a pull-request check to Explorer](docs/guides/explorer-link.md) | The `explorer-link` composite action |
| [Publish approved process output](docs/guides/publish-process-output.md) | `scripts/publish-attempt-output.py` |
| [Documentation guide](docs/documentation-guide.md) | Where documentation goes and how it is written |
| [Direction (pointer)](docs/direction.md) | Where each part of the former direction document went |
| [Legacy](docs/legacy/) | The retired product's docs (history) |
| [Changelog](CHANGELOG.md) | What changed in each release |
