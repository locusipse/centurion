# Contributing to centurion

The organization's code of conduct and security policy apply; GitHub links
them from this repository.

## Prerequisites

- LLVM clang 23+ with its libc++ modules, CMake 4.5+ and Ninja: the
  centurion-engine toolchain, described in the engine's
  [toolchain guide](https://github.com/locusipse/centurion-engine/blob/main/docs/toolchain.md).
- Zig 0.17.1 on arm64 macOS, for Impulsor ([docs/impulsor.md](docs/impulsor.md)).
- The system's libcurl, 7.85.0 or later with HTTPS ([docs/engine.md](docs/engine.md#the-systems-libcurl)).
- Python 3, Doxygen and SQLFluff (`sqlfluff` on the `PATH`, or
  `make sql-lint SQLFLUFF=<absolute path>`) for the full gate. The tests that
  call a model use fake `claude` and `codex` programs and need no login.
- The submodules: `git submodule update --init extern/centurion-engine
  extern/impulsor`, then `make -C extern/impulsor git-setup`.

## Build and test

Run both before pushing:

```sh
make test-all
make test PRESET=asan
```

`make fmt` formats the sources. These are the gate: CI does not run by itself.
[AGENTS.md](AGENTS.md#build-and-verify) has the details and the rules a change
follows (the engine boundary, telemetry that carries ids and never content,
docs by layer).

## Pull requests

- One logical change per pull request, on a branch named by intent (`feat/`,
  `fix/`, `ref/`, `docs/`, `test/`, `build/`).
- Use Conventional Commits and sign off every commit (`git commit -s`). A bug
  fix starts with a failing test committed first, its subject starting
  `Red test:`.
- Add an entry under `## Unreleased` in [CHANGELOG.md](CHANGELOG.md) for any
  change a user can see.
- Change the docs in the same commit as what they describe.
- A change to a contract (an activity, a capability and its grants, a store
  table, a security boundary) needs an architecture decision record first. The
  maintainers keep those records; open an issue that describes the change and
  they will write or ratify the ADR with you.
- Give the result of the verify commands in the pull request.
- Say when a change breaks compatibility.

## Reporting bugs

Open an issue with your versions, your platform and a minimal reproduction.
Report security issues privately, as the security policy says, not in an
issue.
