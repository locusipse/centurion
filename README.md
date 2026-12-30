# Centurion

![A Roman aqueduct spans a river valley above a marching column.](images/banner.webp)

An agent-facing harness substrate: the building blocks a person or an agent
uses to construct, run, watch and evaluate agent loops. Loops are Lua workflows
on [centurion-engine](https://github.com/locusipse/centurion-engine); model
calls and tools are activities, which may be Lua over native capabilities
implemented here. This repository is public and licensed under the MIT
license.

## Status

Status (2026-12-29):

- Works: the `centurion` command runs Lua bundles and scripts through the
  engine's command families with Centurion's activities registered, plus
  `version`, `run watch` and the commands over Centurion's store. `centuriond`
  serves a database over the engine's socket transport; `centurion` goes
  through it, starts one on demand with an idle cooldown, or runs in-process
  with `--local`. The activities are tested offline against a fake `claude`
  and a fake `codex`:
  - the agent activity, `centurion.agent@1` (headless Claude Code in a run's
    worktree), `centurion.agent@2` (Claude Code or Codex, with commands
    under the grant) and `centurion.agent@3` (version 2, and a worktree of
    the call's own on request); their live checks have not been run;
  - model turns with no vendor tool, `centurion.turn@1` (Claude Code, Codex
    or the Anthropic API), the file read `centurion.read_file@1`, and the
    workflow library's `wf.model` and `wf.tool_loop`;
  - `centurion.check@1` and `centurion.commit@1` over the `process.exec` and
    `clock` capabilities (no replay substitute, no resource ceilings, no
    contained execution);
  - Centurion's store activities.
- Built and tested offline: model-call metrics (`centurion run metrics`),
  replay from recordings (`centurion recording export`) and Lua evals
  (`centurion eval`). Paste and run: the translator installs and runs a
  Claude Code workflow script (`js2lua.py --run`), with its fan-out of a
  helper, its `parallel` items with a body and its `pipeline` as child runs,
  `try`/`catch` over script-level errors, options built in a variable and
  `isolation: 'worktree'`, under a
  run cost ceiling that a fan-out's children share, with per-call caps from
  that ceiling and a 25-minute deadline, refused tool uses listed in the
  result instead of ending the run, and directories to read beside the
  repository (`--read-dir`); its live comparison with
  Claude Code has not been run. An observed live run on 2026-12-15 passed the turn eval
  on Claude Code and Codex; two example evals failed live on open findings.
- Partial: the session capability over the Impulsor library is exercised
  offline, and one authenticated Codex exec qualification has passed; the
  full four-profile acceptance on Colours, a three-task test fixture, is
  open. `run watch` and [Centurion
  Explorer](https://github.com/locusipse/centurion-explorer), a separate run
  viewer, read run history; general pushed activity progress is planned.
  Since then: bundle manifests with rehearsal, workflow folders, pools for
  heavy work, approval gates, `git.publish`, and the approval of the folders and
  programs a workflow may be granted (a breaking change; see the
  [changelog](CHANGELOG.md)).
- Not built: write and exec tools in a sandbox, the Lua loop framework, and the
  PR triage and build loops.

The previous product's code, the old `centuriond` with its console, TUI and
gRPC contract, is at the tag `legacy/daemon-final`; its docs are in
[docs/legacy/](docs/legacy/README.md).

## Getting started

Built programs for arm64 macOS and Linux (arm64 and x86_64) are on the
[releases page](https://github.com/locusipse/centurion/releases); the
[installer](https://github.com/locusipse/installer) installs one with one
command. To build from source:

Centurion needs LLVM clang 23+ with its libc++ modules, CMake 4.5+ and Ninja.
The default arm64 macOS build also needs Zig 0.17.1 for Impulsor. See the
[engine toolchain guide](https://github.com/locusipse/centurion-engine/blob/main/docs/toolchain.md)
and [Impulsor build options](docs/impulsor.md).

```sh
git clone https://github.com/locusipse/centurion.git
cd centurion
git submodule update --init extern/centurion-engine extern/impulsor
make -C extern/impulsor git-setup
make build
build/debug/bin/centurion version
build/debug/bin/centurion --help
make test-all
```

`make test-all` also needs Python 3, Doxygen and SQLFluff, and the system's
libcurl 7.85.0 or later with HTTPS (so not Ubuntu 22.04 or RHEL 9); see the
[prerequisites](CONTRIBUTING.md#prerequisites).

## Documentation

| Document | What it covers |
|---|---|
| [Agent guide](AGENTS.md) | How the repository is laid out and the rules a change follows |
| [Construction plan](docs/substrate-roadmap.md) | What each next step builds |
| [Documentation guide](docs/documentation-guide.md) | Where documentation goes, and what voice each kind of document uses |
| [Engine dependency](docs/engine.md) | The engine pin and how it builds |
| [Impulsor](docs/impulsor.md) | The Impulsor session library pin, platform option and fixture test |
| [Author a workflow from a spec](docs/guides/author-a-workflow.md) | The authoring skill and agent, and installing the plugin |
| [Workflow folders](docs/guides/workflow-folders.md) | Listing folders of workflows and starting one by its prefixed name |
| [A bundle's manifest](docs/guides/bundle-manifest.md) | Rehearsing a bundle against its lists and converting an earlier manifest |
| [Folders and programs a run may be granted](docs/guides/grants.md) | The question at a start, the list in `config.toml`, `centurion grant` |
| [Publish a draft pull request](docs/guides/publish-a-draft-pull-request.md) | `git.publish` |
| [Why did an agent call fail](docs/guides/why-did-an-agent-call-fail.md) | Finding the reason in traces and logs |
| [The run contract](docs/run-contract.md) | What another program relies on to start, read, follow and answer a run over the daemon's socket |
| [Limit heavy work](docs/guides/pools.md) | Pools of slots: `[pools]`, `uses` in a workflow, `centurion pool run` and `pool list` |
| [Watch a run](docs/guides/watch-a-run.md) | `run watch`, live terminals and Explorer on a local run |
| [Comment on a spec a run waits on](docs/guides/comment-on-a-spec.md) | `centurion annotate` at a run's spec gate |
| [Back up and restore the database](docs/guides/copy-and-restore.md) | `centurion db backup` and `db restore`, for updating and going back |
| [Centurion's store](docs/guides/centurions-store.md) | The store file, its activities, `plan`, `pr`, `review`, `request show` and `run metrics` |
| [Write an eval](docs/guides/write-an-eval.md) | `centurion eval`: cases, checks, scorers, a starting template, recordings, replayed and live runs |
| [Run Codex exec through Impulsor](docs/guides/codex-exec.md) | The authenticated Codex exec and interactive qualifications (a maintainers' record: it needs an unpublished guest image) |
| [Run the agent activity](docs/guides/agent-activity.md) | Granting, running, inspecting and cleaning up `centurion.agent@1`, `@2` and `@3`: Claude Code, Codex, commands and a worktree per call |
| [Link a pull-request check to Explorer](docs/guides/explorer-link.md) | The `explorer-link` composite action (a maintainers' record: it needs a hosted Explorer deployment) |
| [Publish approved process output](docs/guides/publish-process-output.md) | `scripts/publish-attempt-output.py` |
| [Legacy](docs/legacy/README.md) | The retired product's docs (history) |
| [Changelog](CHANGELOG.md) | What changed in each release |
| [Contributing](CONTRIBUTING.md) | How to build, test and send a change |

## License

MIT; see [LICENSE](LICENSE).
