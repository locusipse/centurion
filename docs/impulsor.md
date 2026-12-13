# The Impulsor dependency

[ADR-0073](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0073-bounded-impulsor-session-calls.md) pins Impulsor as a
first-party source submodule at `extern/impulsor`.

**Pinned:** `bb13e5f723132b8803b4045342c8d4763048bcbc`, the Impulsor commit
that merged [the libghostty-vt version string](https://github.com/locusipse/impulsor/pull/84),
so a build from a tagged checkout no longer fails.

From the Centurion checkout, initialize both direct dependencies and apply
Impulsor's vendored-file attributes:

```sh
git submodule update --init extern/centurion-engine extern/impulsor
make -C extern/impulsor git-setup
```

`CENTURION_IMPULSOR_SESSION` defaults on for arm64 macOS targets. It selects
Impulsor's library-only build after Centurion configures its own engine.
The nested engine and Impulsor CLI are outside the build graph. Impulsor's
terminal backend uses Zig `0.17.1`, which must be on `PATH`. The enabled
build uses Centurion's existing LLVM toolchain and sanitizer preset.
[Impulsor toolchain](https://github.com/locusipse/impulsor/blob/bb13e5f723132b8803b4045342c8d4763048bcbc/docs/toolchain.md)

For a build of the generic Centurion CLI without this dependency, configure
with `cmake --preset debug -DCENTURION_IMPULSOR_SESSION=OFF`. Unsupported
target platforms default to this setting. A build that distributes a binary
linked with the local session library must stage the Impulsor
`terminal-licenses` component with it. Impulsor is added `EXCLUDE_FROM_ALL`,
so CMake skips its install rules; `cmake --install` therefore runs them for
that component and puts the notices in `share/impulsor/licenses/`, beside the
plugin's `share/centurion/`.

`session_process::request` has an opt-in `stdout_sink_` for a caller that
classifies its own stdout, which the agent runner
([ADR-0085](https://github.com/locusipse/products/blob/main/centurion/adrs/centurion-0085-the-agent-activity.md), proposed) uses: it receives the
complete captured bytes once and `run` reports only the lifecycle. The Colours
path leaves it empty, so its receipts still carry no output.

The host tests use synthetic processes to exercise the PTY, private
headless stdout, and guarded terminal recording. A separate test drives
the native session activity and checks the retained effect receipt,
including a failed SQLite settlement. Generic Centurion entry points
refuse a grant of `session.run`.
[Colours session acceptance](substrate-roadmap.md#colours-session-acceptance)

## Terminal playback fixture

On an Impulsor-enabled build, generate a local database and finalized v3 casts
for each capture policy. Use a fresh directory each time.

```sh
export CENTURION_PLAYBACK_FIXTURE="$(mktemp -d)"
build/debug/src/host/centurion_host_tests 'Centurion calls a granted Impulsor fixture*'
```

Both runs execute a fixed local command that exits 1 on its first attempt and
0 on its second. The full-capture run retains both receipts and casts. The
metadata run omits recorded output. Each directory contains `centurion.db`.
Serve that database and point Explorer's `EXPLORER_RECORDINGS_DIR` at its
directory to inspect the attempts. The automated browser check is documented
in [Explorer](https://github.com/locusipse/centurion-explorer/blob/main/docs/guides/session-recordings.md).
