# The Impulsor dependency

[ADR-0073](adr/0073-bounded-impulsor-session-calls.md) pins Impulsor as a
first-party source submodule at `extern/impulsor`.

**Pinned:** `d36aaae67fef27f9c0ddc27b68f18d102cc7c520`, the Impulsor commit
that merged the [consumer build and direct argv support](https://github.com/locusipse/impulsor/pull/67).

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
[Impulsor toolchain](https://github.com/locusipse/impulsor/blob/d36aaae67fef27f9c0ddc27b68f18d102cc7c520/docs/toolchain.md)

For a build of the generic Centurion CLI without this dependency, configure
with `cmake --preset debug -DCENTURION_IMPULSOR_SESSION=OFF`. Unsupported
target platforms default to this setting. A build that distributes a binary
linked with the local session library must stage the Impulsor
`terminal-licenses` component with it.

The host tests link the real library and use a synthetic process to
exercise the CMake boundary, the PTY, and the fixture capability's effect
receipt. The production registry does not grant the vendor session
capability yet. [Colours session acceptance](substrate-roadmap.md#colours-session-acceptance)
