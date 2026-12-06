# Centurion

An agent-facing harness substrate: the building blocks a person or an agent
uses to construct, run, watch and evaluate agent loops. Loops are Lua workflows
on [centurion-engine](https://github.com/locumipsum/centurion-engine); model
calls and tools are activities, which may be Lua over native capabilities
implemented here. The product shape is CI for agent loops.

- Direction: [docs/direction.md](docs/direction.md)
- What gets built next: [docs/substrate-roadmap.md](docs/substrate-roadmap.md)
- Decisions: [docs/adr/](docs/adr/README.md)
- The engine dependency: [docs/engine.md](docs/engine.md)

**Status, 2026-12-05:** Centurion builds on centurion-engine
([ADR-0058](docs/adr/0058-centurion-consumes-centurion-engine.md)). The
`centurion` binary runs Lua bundles and scripts through the engine's
commands (`bundle`, `script`, `run`, …), with Centurion's activities
registered. No Centurion activity exists yet; the model-call activity is the
next roadmap step. `centuriond` is rebuilt on
the engine later (roadmap step 4b), with the on-demand daemon and idle
cooldown. The previous product's code, the old `centuriond` with its console,
TUI and gRPC contract, is at the tag `legacy/daemon-final` and its docs are in
[docs/legacy/](docs/legacy/).

## Build

Needs LLVM clang 23+ with its libc++ modules, CMake 4.5+ and Ninja; see the
engine's [toolchain guide](https://github.com/locumipsum/centurion-engine/blob/master/docs/toolchain.md).

```sh
git clone --recurse-submodules git@github.com:locumipsum/centurion.git
cd centurion
make build
build/debug/bin/centurion version
build/debug/bin/centurion --help
make test-all
```
