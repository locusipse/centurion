# The engine dependency

Centurion runs on [centurion-engine](https://github.com/locusipse/centurion-engine)
([ADR-0058](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0058-centurion-consumes-centurion-engine.md)). The engine is a
**git submodule** at `extern/centurion-engine`, pinned to an engine commit and
built from source as a CMake subproject, as
[impulsor](https://github.com/locusipse/impulsor/blob/main/docs/engine.md)
does. That is ADR-0058's recorded exception to the dependency convention, for
the first-party engine only: the engine has no releases, and features Centurion
needs land there first.

**Pinned:** `5f87a06`, the engine's `main` after P-195 merged (centurion-engine#135). On top of the previous pin (`2413a75`), it brings the docs of P-136's use cases (`05892fd`); P-175's and P-194's docs, code comments and formatter settings, which change no behaviour; P-177, which puts the engine on [etcli-cpp](https://github.com/locusipse/etcli-cpp) v0.1.0: `centurion.engine.cli` and CLI11 are gone, the command families are etcli trees that a binary composes into one compile-time tree of its own, and the commands' parse errors, help and exit codes are etcli's ([ADR-0037](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0037-commands-as-etcli-cpp-trees.md); [docs/cli.md](https://github.com/locusipse/centurion-engine/blob/5f87a06ce5f0bac93d6d266f2e591f9d83f07f17/docs/cli.md)); and P-195's extension of a family, so that a family function takes a consumer's extra subcommands and `run watch` and `run metrics` stay in the engine's `run` group ([ADR-0038](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-engine-0038-a-consumer-adds-commands-to-a-family.md)). `2413a75` was the engine's `main` after P-136 merged (centurion-engine#131). On top of the pin before it (`256807a`), it brings the engine's `main` up to `824bf93`, which changed only its docs and build files, and one change: `capability_context` carries `activity_type_`, the registered type of the activity making the call, so Centurion's telemetry names each capability call's activity and logs a failed check ([ADR-0122](https://github.com/locusipse/products/blob/4e556de47a3598c402463b3e1310aff2380bf08c/centurion/adrs/0122-the-calling-activity-in-the-capability-context.md); [docs/cli.md](https://github.com/locusipse/centurion-engine/blob/c32188782ff9e3e8f806c6c4dfb38d7cb97c20ff/docs/cli.md#capabilities-and-grants)). `256807a` was the engine's `main` after P-81's transport fix. On top of the pin before it (`908b180`), it brought one change: a consumer's open stream, such as `centuriond`'s `centurion.workspace.watch`, counts as a request in flight, so it keeps an on-demand daemon up and the cooldown runs from when the last one ends ([ADR-0098](https://github.com/locusipse/products/blob/main/centurion/adrs/0098-consumer-operations-on-the-daemon.md), decision 7; [docs/protocol.md](https://github.com/locusipse/centurion-engine/blob/256807ad3f2b870fa276b24d338bc573d09ebe14/docs/protocol.md)). `908b180` was the engine's `main` after the daemon and telemetry work of P-80 and P-82. On top of the pin before it (`4b9669b`, calling run provenance in the capability context, ADR-0036), it brought `run.signal` on the daemon ([ADR-0097](https://github.com/locusipse/products/blob/acee410ca6a84dad98ed0fe72ada41f3044e9600/centurion/adrs/0097-run-signal-on-the-daemon.md)), consumer operations that run inside the daemon as the caller ([ADR-0098](https://github.com/locusipse/products/blob/acee410ca6a84dad98ed0fe72ada41f3044e9600/centurion/adrs/0098-consumer-operations-on-the-daemon.md)), `serve_options::direct_actions`, which withholds `interaction.answer` and `run.signal` from socket callers ([ADR-0099](https://github.com/locusipse/products/blob/acee410ca6a84dad98ed0fe72ada41f3044e9600/centurion/adrs/0099-a-daemon-may-withhold-direct-actions.md)), idle retirement, the `daemon.status`, `stop`, `hold` and `release` operations, a client that starts or joins a daemon on demand, and the `--daemon never|join|auto`, `--daemon-wait` and `serve status|stop` options of the command families ([docs/cli.md](https://github.com/locusipse/centurion-engine/blob/908b180e937a1233b47af77467ca4080db4bae3e/docs/cli.md)); and the engine's telemetry: a first-party OTLP/HTTP JSON exporter, run-lifecycle spans and metrics, and structured log records bridged to OTLP logs ([ADR-0104](https://github.com/locusipse/products/blob/30a4e96652b3aa9b704b5d0610332149b2bbfbb8/centurion/adrs/0104-telemetry-through-a-first-party-otlp-exporter.md)). `--daemon never` keeps the earlier in-process behaviour. `centuriond` ([ADR-0100](https://github.com/locusipse/products/blob/798410609693612edf66abf0a277c8e0b8b51a49/centurion/adrs/0100-centuriond.md)) uses the transport's `serve_options::direct_actions` and `operations`, the idle retirement and the daemon operations; Centurion's own operations come next. `centuriond` and `centurion` install the telemetry exporter and the OTLP log sink, and Centurion's capability calls and operations emit their own spans, metrics and structured logs through the engine's interface ([ADR-0105](https://github.com/locusipse/products/blob/main/centurion/adrs/0105-centurions-telemetry.md)).
Bump the pin in its own change, and say in the pull request what the bump
brings.

## Cloning and updating

```sh
git clone git@github.com:locusipse/centurion.git
cd centurion
git submodule update --init extern/centurion-engine
```

For session builds, also initialize the [Impulsor dependency](impulsor.md).

The submodule's URL is relative (`../centurion-engine.git`), so it uses the
same host and protocol as this clone's `origin`.

To move to a newer engine, check out the commit in the submodule and commit
the new pointer:

```sh
git -C extern/centurion-engine fetch origin
git -C extern/centurion-engine checkout <commit>
git add extern/centurion-engine
```

Pin a commit on the engine's `main`, or on an open engine pull request this
change depends on; say which in the pull request.

## How it builds

The top-level [CMakeLists.txt](../CMakeLists.txt) adds the engine with
`add_subdirectory(... EXCLUDE_FROM_ALL SYSTEM)`, so:

- only the engine libraries a target links are built;
- the engine's own tests, lint targets and toolchain checks are skipped (it
  is not the top-level project);
- `CENTURION_ENGINE_SANITIZER` follows `CENTURION_SANITIZER`, so the `asan`
  and `tsan` presets instrument the engine too.

**Shared dependency set.** Centurion's common packages come from the
engine's committed trees under `extern/centurion-engine/vendor/`, at the
engine's pins ([cmake/dependencies.cmake](../cmake/dependencies.cmake)). The
Impulsor library shares the engine's Glaze pin and builds its own vendored
libghostty-vt. Catch2, which the engine adds only as a top-level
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
- The `centurion` binary composes the engine's command families
  (`centurion.engine.commands`, engine ADR-0025) with its own commands into one
  compile-time etcli-cpp tree over Centurion's runtime options, so the engine's
  commands run Centurion's activities; how that tree is declared is described
  once, in the `src/cmds/centurion/` entry of [AGENTS.md](../AGENTS.md). Its
  global defaults name
  `centuriond` (or `$CENTURIOND`) as the daemon `--daemon auto` starts, with a
  cooldown of `[daemon] idle_exit` from the home's `config.toml`, else five
  minutes, and `centurion <version>` as the server it requires;
  `--daemon auto` is its default (ADR-0100 section 4), where
  `centurion-workflow`'s is `join`.
- `centurion.daemon` is `centuriond`'s composition
  ([ADR-0100](https://github.com/locusipse/products/blob/798410609693612edf66abf0a277c8e0b8b51a49/centurion/adrs/0100-centuriond.md)): the
  registry and runtime options both binaries open, and `serve`, `serve status`
  and `serve stop`. `serve` migrates Centurion's store, then takes the engine's
  `daemon_lock`, recovers and calls `transport::server::start` with
  `direct_actions_ = false` and Centurion's consumer operations (none yet), so
  `interaction.answer` and `run.signal` are not served to any socket caller.
  The `centuriond` binary runs it, with `serve` implied when its command line
  names no command (`centuriond --database X --idle-exit 5m`), and `centurion
  serve` is the same composition in the foreground. The engine's own `serve`
  family is not added: it has no way to pass those options. The database is
  `--database`, else `$CENTURION_DATABASE`, else `[daemon] database` of the home's
  `config.toml`, else `<home>/data/centurion.db` (the home is `$CENTURION_HOME`, else
  `~/.centurion`; ADR-0114). The tree declares no default for `--database`: the
  resolved path reaches the parser at run time through `daemon::environment`, so
  the engine's own resolution agrees. The commands
  are documented once, in the engine's
  [docs/cli.md](https://github.com/locusipse/centurion-engine/blob/main/docs/cli.md).

## The system's libcurl

One library comes from the host instead of the engine's set: libcurl, for
the `anthropic` vendor of `turn.call`
([ADR-0116](https://github.com/locusipse/products/blob/fe9177588535507839f6b10c17797d445f0d2a69/centurion/adrs/0116-the-anthropic-api-vendor.md) section 6).
[cmake/libcurl.cmake](../cmake/libcurl.cmake) finds it with CMake's own
`FindCURL` module, never a `CURLConfig.cmake` a curl build installed, then
builds and runs a small program against it, and fails the configure with one
line naming the package to install when it is missing, older than 7.85.0 or
built without HTTPS:

- macOS: the SDK's libcurl and headers; nothing to install.
- Debian and Ubuntu: `libcurl4-openssl-dev` to build, `libcurl4` to run.
- Fedora and RHEL: `libcurl-devel` to build, `libcurl` to run.

Hosts whose libcurl is older than 7.85.0, such as Ubuntu 22.04 and RHEL 9,
cannot build Centurion. The TLS library, the trust store and their security
updates are the system's.
