# The engine dependency

Centurion runs on [centurion-engine](https://github.com/locusipse/centurion-engine).
The engine is a **git submodule** at `extern/centurion-engine`, pinned to an
engine commit and built from source as a CMake subproject, as
[impulsor](https://github.com/locusipse/impulsor/blob/main/docs/engine.md)
does. The dependency convention otherwise takes third-party packages as
pinned release archives; the engine is the exception because it is
first-party, has no releases, and features Centurion needs land there first.

**Pinned:** `b095b68`. What the recent pins brought,
newest first:

- `b095b68`: `store::runs_in_file` lists every run of a database file, without
  migrating it or making a file beside it, and never gives a short list without
  an error. `db rejoin` compares two databases by it.
- `cc714c0`: a scheduler that lost an activity's lease drops the attempt and goes on, and a `once` call under way is
  not repeated; an attempt that lost its lease or was told to stop starts no capability call; a scheduler that ends on
  an error is no longer running, and the server retires.
- `62c519c`: a runtime may open its database for reading only (`runtime_options::read_only_`): nothing is migrated,
  recorded or configured, and an older schema is `schema_older`. The commands that only read open it so.
- `846c5f7`: a bundle may bring its own Lua activity (`activities`, surface
  `lua-5.5-v15`), which a host allows and may answer in its place; `hash.sha256`
  in Lua; a blank in `needs` may take a list of strings.
- `404d7c0`: a start tells which bundles keep another copy of the host's modules; a stored digest of another form reads
  as none.
- `d9071ab`: a start tells the content digest of a bundle and of every bundle it lists, which the list of folders and
  programs holds approvals by; an install says when it keeps the first copy of the host's modules; a failed workflow
  says why.
- `e7822736`: slots for code a start gives a bundle (migration 0016, surface `lua-5.5-v13`).
- `67506f9`: a command sends nothing to a daemon that serves another database
  schema, or says none; a start's request key is made once, so a lost answer
  starts nothing twice.
- `5bed6bf`: a program that brings a migration migrates nothing while another
  process's daemon serves the database, and says to stop it; a held start whose
  admission the grant policy refuses answers `still_held`.
- `52db44d`: blanks in a bundle's `needs`, filled from a start's input, and held
  starts: a host's start check (`runtime_options::start_check_`) may hold a start
  with a question, which `runtime::settle_start` answers (migration 0015).
  Centurion's list of folders and programs is on top.
- `1b757ef`: one manifest form (`schema_version` 2, migration 0014), which the
  engine holds runs to: the output contract at completion, `children`, option
  bounds and pools. A bundle of the earlier form is refused when installed or
  started. Centurion's rehearsal and conversion are on top
  ([docs/guides/bundle-manifest.md](guides/bundle-manifest.md)).
- `624b029`: pools of slots. A step's activity call states what it takes
  (`uses`, surface `lua-5.5-v12`), a bundle's manifest the most its runs take
  (`pools`), the host sets the pools (`runtime_options::pools_`), the daemon
  protocol has `pool.acquire`, `pool.status`, `pool.release` and `pool.list`,
  and the command line gives `pool list`. Centurion's `[pools]`, `pool run` and
  leases are on top ([docs/guides/pools.md](guides/pools.md)).
- `16d749e`: [etcli-cpp](https://github.com/locusipse/etcli-cpp) v0.3.0, and the
  engine's command templates take a tree by reference, so symbol names and
  debug information no longer spell out the whole command tree. A tree must be
  a constant with static storage, and a template here that forwards one must
  take `auto const& Tree`.
- `69d91c0`: the engine's `main` up to the merge of its telemetry change. Run
  and attempt lifecycle signals are taken from the store's commit point; the
  backlog gauges, the lease, recovery and pruning counters exist; a request is
  part of the run's trace; an activity's span has the attempt's span as its
  parent (`span_id_of(attempt_id, 0)`). A failure's code is exported and its
  message stays on stderr: a log field marked local (`log::field::local`) is
  dropped by the OTLP sink, and a label value is bounded (`otel::bounded_label`).
  Centurion's capabilities use the local field and the bounded label for the
  signals they add.
- `59873c6`: on top of `dbbf4a9`, `capability::implementation_of(input)`, which the
  effect log calls for the implementation label of each call and which answers
  the descriptor's label by default. Centurion's agent capability answers by
  the call's vendor and contract, so `run effects` names the implementation
  that answered a call, and its wrappers pass the question on.

- `dbbf4a9`: the engine's command line on
  [etcli-cpp](https://github.com/locusipse/etcli-cpp) v0.2.0, which bounds
  names (commands, options, positionals, aliases, value names, environment
  variables, defaults, completion candidates, constraint members and the
  replacement a deprecation names) by `max_name_`, apart from help text, which
  `max_text_` bounds alone; a name over `max_name_` fails `etcli::valid`. The
  engine's own profiles set `max_name_` to 32, and a consumer's profile sets
  its own: Centurion's tree uses 22 and `centuriond`'s 18, so the binaries no
  longer store every name at the length of their longest help text. On top of
  the previous pin (`e86c4bc`), it takes the engine's `main` up to `e5f8a1d`,
  where the admission of a bundle run (`bundle_run_admission`) also names the
  request key its start carried, an additive read with no migration. Both
  changes were needed: the command line change is the one the smaller
  binaries use, and the request key is how `delivery start --resume` finds the
  choices it stored under that key before the run started (a child run has no
  admission, so a consumer reads its root's).
- `e86c4bc`: the engine's `main` up to `cfcb4d1`, and a client fix: a follow
  that times out cancels its stream on the daemon and reads to its end, so a
  `--wait` that follows a run in five-second slices no longer runs out of the
  connection's 64 open requests after about five minutes
  ([docs/protocol.md](https://github.com/locusipse/centurion-engine/blob/e86c4bc326f88de81b1c36bf27f1d8a516023960/docs/protocol.md)).
- `5f87a06`: the engine's own docs, code comments and formatter settings,
  which change no behaviour; the engine's command line on
  [etcli-cpp](https://github.com/locusipse/etcli-cpp) v0.1.0, so its command
  families are etcli trees that a binary composes into one compile-time tree
  of its own, and the commands' parse errors, help and exit codes are etcli's
  ([docs/cli.md](https://github.com/locusipse/centurion-engine/blob/5f87a06ce5f0bac93d6d266f2e591f9d83f07f17/docs/cli.md));
  and a family function that takes a consumer's extra subcommands, so
  `run watch` and `run metrics` stay in the engine's `run` group.
- `2413a75`: the engine's `main` up to `824bf93`, which changed only its docs
  and build files, and one change: `capability_context` carries
  `activity_type_`, the registered type of the activity making the call, so
  Centurion's telemetry names each capability call's activity and logs a
  failed check
  ([docs/cli.md](https://github.com/locusipse/centurion-engine/blob/c32188782ff9e3e8f806c6c4dfb38d7cb97c20ff/docs/cli.md#capabilities-and-grants)).
- `256807a`: a consumer's open stream, such as `centuriond`'s
  `centurion.workspace.watch`, counts as a request in flight, so it keeps an
  on-demand daemon up and the cooldown runs from when the last one ends
  ([docs/protocol.md](https://github.com/locusipse/centurion-engine/blob/256807ad3f2b870fa276b24d338bc573d09ebe14/docs/protocol.md)).
- `908b180`: `run.signal` on the daemon, consumer operations that run inside
  the daemon as the caller, `serve_options::direct_actions`, which withholds
  `interaction.answer` and `run.signal` from socket callers, idle retirement,
  the `daemon.status`, `stop`, `hold` and `release` operations, a client that
  starts or joins a daemon on demand, and the `--daemon never|join|auto`,
  `--daemon-wait` and `serve status|stop` options of the command families
  ([docs/cli.md](https://github.com/locusipse/centurion-engine/blob/908b180e937a1233b47af77467ca4080db4bae3e/docs/cli.md));
  and the engine's telemetry: a first-party OTLP/HTTP JSON exporter,
  run-lifecycle spans and metrics, and structured log records bridged to OTLP
  logs. `--daemon never` keeps the earlier in-process behaviour.
- `4b9669b`: the calling run's provenance in the capability context.

`centuriond` uses the transport's `serve_options::direct_actions` and
`operations`, the idle retirement and the daemon operations, and serves
Centurion's own operations. `centuriond` and `centurion` install the
telemetry exporter and the OTLP log sink, and Centurion's capability calls and
operations emit their own spans, metrics and structured logs through the
engine's interface.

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

**Licence notices.** The programs link the engine and its packages, so
`cmake --install` installs their notices as the `third-party-licenses`
component, under `share/centurion/licenses/<package>/`: Centurion's and the
engine's `LICENSE`, and those of abseil, Botan, etcli-cpp, Glaze, Quill, RE2
and uuidv7-h, read from the engine's trees at the pinned commit. Lua and
SQLite carry their notice in a header, so
[cmake/licenses.cmake](../cmake/licenses.cmake) writes it to a `NOTICE` file.
Configure fails when an expected notice is missing, so a pin bump that moves
one is caught before a release. Catch2 is linked only by the tests. Impulsor's
notices are installed separately ([Impulsor](impulsor.md)).

Targets link the engine through its aliases, such as
`centurion_engine::runtime`. The architecture check treats them as third
party.

## What Centurion uses

- `centurion.host` builds the extension registry of Centurion's activities
  and the runtime options a Centurion process opens the engine with. Its test
  runs a Lua bundle through an activity on that registry. The capabilities it
  registers, with their contracts and the processes they start, are
  `centurion.capabilities`.
- The `centurion` binary composes the engine's command families
  (`centurion.engine.commands`) with its own commands into one
  compile-time etcli-cpp tree over Centurion's runtime options, so the engine's
  commands run Centurion's activities; how that tree is declared is described
  once, in the `src/cmds/centurion/` entry of [AGENTS.md](../AGENTS.md). Its
  global defaults name
  `centuriond` (or `$CENTURIOND`) as the daemon `--daemon auto` starts, with a
  cooldown of `[daemon] idle_exit` from the home's `config.toml`, else five
  minutes, and `centurion <version>` as the server it requires;
  `--daemon auto` is its default, where
  `centurion-workflow`'s is `join`.
- `centurion.daemon` is `centuriond`'s composition: the
  registry and runtime options both binaries open, and `serve`, `serve status`
  and `serve stop`. `serve` migrates Centurion's store, then takes the engine's
  `daemon_lock`, recovers and calls `transport::server::start` with
  `direct_actions_ = false` and Centurion's consumer operations, so
  `interaction.answer` and `run.signal` are not served to any socket caller.
  The `centuriond` binary runs it, with `serve` implied when its command line
  names no command (`centuriond --database X --idle-exit 5m`), and `centurion
  serve` is the same composition in the foreground. The engine's own `serve`
  family is not added: it has no way to pass those options. The database is
  `--database`, else `$CENTURION_DATABASE`, else `[daemon] database` of the home's
  `config.toml`, else `<home>/data/centurion.db` (the home is `$CENTURION_HOME`, else
  `~/.centurion`). The tree declares no default for `--database`: the
  resolved path reaches the parser at run time through `daemon::environment`, so
  the engine's own resolution agrees. The commands
  are documented once, in the engine's
  [docs/cli.md](https://github.com/locusipse/centurion-engine/blob/main/docs/cli.md).

## The system's libcurl

One library comes from the host instead of the engine's set: libcurl, for
the `anthropic` vendor of `turn.call`.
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
