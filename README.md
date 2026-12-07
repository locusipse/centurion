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
