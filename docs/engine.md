# The engine dependency

Centurion runs on [centurion-engine](https://github.com/locumipsum/centurion-engine)
([ADR-0058](adr/0058-centurion-consumes-centurion-engine.md)). The engine is a
**git submodule** at `extern/centurion-engine`, pinned to an engine commit and
built from source as a CMake subproject, as
[impulsor](https://github.com/locumipsum/impulsor/blob/main/docs/engine.md)
does. That is ADR-0058's recorded exception to the dependency convention, for
the first-party engine only: the engine has no releases, and features Centurion
needs land there first.

**Pinned:** `9d83645`, the head of engine pull request
[#79](https://github.com/locumipsum/centurion-engine/pull/79), which shares the
engine's command families with consumer binaries (engine ADR-0025). It is
engine `master` on 2026-12-05 (ADR-0024, engine version 0.1.0) plus that
change. Once #79 merges, move the pin to the merge commit. Bump the pin in its
own change otherwise, and say in the pull request what the bump brings.

## Cloning and updating

```sh
git clone --recurse-submodules git@github.com:locumipsum/centurion.git
# or, in an existing clone:
git submodule update --init
```

The submodule's URL is relative (`../centurion-engine.git`), so it uses the
same host and protocol as this clone's `origin`.

To move to a newer engine, check out the commit in the submodule and commit
the new pointer:

```sh
git -C extern/centurion-engine fetch origin
git -C extern/centurion-engine checkout <commit>
git add extern/centurion-engine
```

Pin a commit on the engine's `master`, or on an open engine pull request this
change depends on; say which in the pull request.

## How it builds

The top-level [CMakeLists.txt](../CMakeLists.txt) adds the engine with
`add_subdirectory(... EXCLUDE_FROM_ALL SYSTEM)`, so:

- only the engine libraries a target links are built;
- the engine's own tests, lint targets and toolchain checks are skipped (it
  is not the top-level project);
- `CENTURION_ENGINE_SANITIZER` follows `CENTURION_SANITIZER`, so the `asan`
  and `tsan` presets instrument the engine too.

**One dependency set.** Every third-party package comes from the engine's
committed trees under `extern/centurion-engine/vendor/`, at the engine's pins
([cmake/dependencies.cmake](../cmake/dependencies.cmake)). Centurion vendors
nothing of its own yet. Catch2, which the engine adds only as a top-level
project, is declared here with the engine's exact arguments so it resolves to
the engine's tree; keep the two declarations equal. A package the engine
doesn't have gets this repository's own `vendor/`, under the engine's rules.

Targets link the engine through its aliases, such as
`centurion_engine::runtime`. The architecture check treats them as third
party.

## What Centurion uses

- `centurion.host` builds the extension registry of Centurion's activities
  and the runtime options a Centurion process opens the engine with. Its test
  runs a Lua bundle through an activity on that registry.
- The `centurion` binary adds the engine's command families
  (`centurion.engine.commands`, engine ADR-0025: `db`, `bundle`, `script`,
  `run`, `interaction`, `serve`) over Centurion's runtime options, so they run
  Centurion's activities, plus its own `version`. The database is
  `--database`, else `$CENTURION_DATABASE`, else `centurion.db`. The commands
  are documented once, in the engine's
  [docs/cli.md](https://github.com/locumipsum/centurion-engine/blob/master/docs/cli.md).
