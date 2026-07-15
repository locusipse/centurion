# 0016 — FTXUI for the CLI full-screen terminal renderer

- Status: accepted
- Date: 2026-07-15

## Context

The daemon-owned interactive console needs a full-screen terminal renderer with
keyboard input, resize events, styled regions, Unicode-aware layout, and
reliable restoration of terminal modes and the alternate screen. The renderer
is a client presentation layer under `src/cmd/cli`; ADR-0010 prohibits it from
acquiring daemon execution authority or becoming a shared runtime dependency.

The project vendors application dependencies as pinned, integrity-checked
release archives through CPM. The selected library must therefore provide a
reviewable source release, support the project's macOS and Linux toolchains,
integrate without a package-manager lookup, and permit its tests, examples,
documentation, modules, and install rules to remain outside Centurion's build.

## Decision

Vendor FTXUI 7.0.0 from the official GitHub tag archive
`https://github.com/ArthurSonzogni/FTXUI/archive/refs/tags/v7.0.0.tar.gz`, pinned
to SHA-256
`14bef1f8caff548c49af8eeadfca21910d66e93e68237f0c3d20236b60c01e7e`.
CPM supplies it from the committed `vendor/` cache with `SYSTEM YES` and
`EXCLUDE_FROM_ALL YES`; FTXUI documentation, examples, modules, tests, fuzzers,
and install rules are disabled.

Only the CLI-private `centurion_cli_app` target links `ftxui::component`.
FTXUI's component target brings its DOM and screen targets transitively. No
daemon command target or command-neutral library may link FTXUI, and selecting
it does not move TUI state or rendering into `src/lib`. This decision establishes
only the dependency seam; it does not implement the TUI.

Centurion retains responsibility for terminal safety. Daemon-provided content
is untrusted and must be escaped or rejected before it reaches FTXUI elements;
FTXUI never receives bearer tokens, direct store access, workflow handles, or
shell authority. The TUI uses FTXUI's application lifecycle and alternate-screen
support, but the command application must coordinate normal exit, cancellation,
connection failure, and handled signals so every path leaves the event loop and
runs terminal cleanup. Library cleanup is a mechanism, not evidence that the
application's restoration contract passed.

The renderer implementation must be tested with deterministic controller-event
fixtures and pseudo-terminal scenarios. Gates must cover keyboard-only controls,
resize and narrow-terminal behavior, Unicode and long content, hostile control
sequences, normal exit, cancellation, connection loss, and handled-signal
restoration. REPL/TUI parity tests must prove that presentation differences do
not change daemon requests or reduced durable state.

## Alternatives considered

- **Notcurses.** It provides a capable full-screen rendering and input stack,
  but adds a larger native dependency surface and transitive system-library
  integration burden. That complicates Centurion's committed-source cache,
  static CLI delivery, and macOS/Linux parity without supplying a needed daemon
  capability.
- **A project-owned terminal layer.** Direct termios/ANSI handling would avoid
  a third-party dependency and could be narrowly tailored. It would also make
  Centurion responsible for input decoding, resize delivery, Unicode cell
  width, layout, alternate-screen transitions, and restoration across failure
  paths. That duplicates mature presentation machinery and expands the
  security-sensitive terminal surface before the console behavior is proven.
- **FTXUI as a shared library dependency.** Rejected because the TUI is
  command-owned presentation policy. A shared edge would invite non-CLI code to
  depend on terminal concepts and would weaken ADR-0010's target boundary.

## Consequences

The CLI gains a focused, dependency-free upstream TUI toolkit with CMake targets
for input, layout, styling, resize handling, and terminal lifecycle. The vendored
source increases repository size and must be upgraded deliberately by changing
the version, archive hash, vendor subtree, dependency tables, and—if the
architectural contract changes—a superseding ADR.

FTXUI does not sanitize application content or prove cleanup under Centurion's
process lifecycle. Those remain explicit implementation and adversarial-test
obligations. The line REPL, daemon, wire contract, durable console state, and
workflow execution remain independent of FTXUI.
