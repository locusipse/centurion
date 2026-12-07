# The Impulsor dependency

[ADR-0073](adr/0073-bounded-impulsor-session-calls.md) pins Impulsor as a
first-party source submodule at `extern/impulsor`.

**Pinned:** `bee39ae7cdfee0ad665f85fd4d7cb3e54727692b`, the Impulsor commit
that merged [guarded recording and headless input controls](https://github.com/locusipse/impulsor/pull/69).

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
[Impulsor toolchain](https://github.com/locusipse/impulsor/blob/bee39ae7cdfee0ad665f85fd4d7cb3e54727692b/docs/toolchain.md)

For a build of the generic Centurion CLI without this dependency, configure
with `cmake --preset debug -DCENTURION_IMPULSOR_SESSION=OFF`. Unsupported
target platforms default to this setting. A build that distributes a binary
linked with the local session library must stage the Impulsor
`terminal-licenses` component with it.

The host tests use synthetic processes to exercise the PTY, private
headless stdout, and guarded terminal recording. A separate test drives
the native session activity and checks the retained effect receipt,
including a failed SQLite settlement. Generic Centurion entry points
refuse a grant of `session.run`.
[Colours session acceptance](substrate-roadmap.md#colours-session-acceptance)
