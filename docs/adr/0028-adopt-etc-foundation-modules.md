# 0028 — Adopt locumipsum/etc for foundation modules

- Status: accepted
- Date: 2026-07-20

## Context

Centurion carries several foundation modules that are not product code:
classified-error carrier (`centurion.error`), logging facade
(`centurion.log`), configuration schema/loader (`centurion.config`'s
`:schema`/`:loader` partitions), JSON handling (raw simdjson includes in ten
implementation units plus seven duplicated hand-rolled JSON-string escapers),
and command-line parsing (`centurion.argparse`, a runtime-builder facade over
vendored CLI11).

[locumipsum/etc](https://github.com/locumipsum/etc) v0.1.0 — a C++23
modules-first, `import std;` extension framework — now provides maintained
counterparts: `etc.error` (byte-identical to `centurion.error` modulo
namespace), `etc.log` (superset facade over the same pinned spdlog 1.17.0),
`etc.config` (superset of the schema/loader partitions), `etc.json` (an
expected-based facade over the same pinned simdjson 4.6.4 DOM API with a
strict RFC 8259 writer), and `etc.argpcli` (a consteval, pure-`import std`
argument parser). Keeping first-party copies means divergence from the shared
library without any compensating product value.

Two constraints shape the adoption mechanics:

- The vendoring convention (release archives, `URL` + `URL_HASH`, committed
  `vendor/`) must hold. `etc` lives in a **private** repository, so the
  archive download needs authentication — but only at vendoring/upgrade time,
  because the extracted tree is committed.
- CPM keys its source cache on a hash of the download arguments. An
  authentication header that is present only when a token is exported would
  fork the cache path, so the cache key must be pinned independently of the
  auth argument.

## Decision

Vendor **locumipsum/etc v0.1.0** through CPM as a release archive and adopt
its foundation modules as follows:

1. **`etc.error` replaces `centurion.error`** wholesale; domain modules keep
   their `error = …basic_error<error_code>` aliases, so call sites are
   unchanged. `src/lib/error/` is deleted.
2. **`etc.log` replaces `centurion.log`**; the `info`/`warn`/`error` template
   signatures are identical. `src/lib/log/` is deleted. spdlog remains
   vendored at the same pinned version, now consumed by `etc.log` only.
3. **`etc.config` replaces the `:schema`/`:loader` partitions of
   `centurion.config`.** The `~/.centurion/` layout API (`paths`,
   `resolve_paths`, `ensure_directory`, `resolve_endpoint_port`,
   `ensure_bearer_token`, `load_file_settings`) has no upstream counterpart
   and remains in a slimmed `centurion.config`, including its `error_code`
   with `unresolved_home`.
4. **`etc.json` becomes the only JSON seam.** Raw `#include <simdjson.h>`
   translation units migrate to `etc.json`'s expected-based DOM facade;
   hand-rolled escapers and `std::format` JSON bodies migrate to its strict
   writer. simdjson remains vendored, consumed by `etc.json` only. The one
   upstream gap (`simdjson::minify` re-serialization of a parsed subtree) is
   closed with a local recursive value→writer walk.
5. **`etc.argpcli` replaces `centurion.argparse`, and vendored CLI11 is
   removed.** The two grammars (CLI, daemon invocation) are rewritten against
   the consteval declaration surface; environment-variable fallback, list
   splitting, positivity checks, and narrow-integer range checks move into a
   thin post-parse layer owned by the consumers. `src/lib/argparse/` is
   deleted.

Vendoring mechanics: the `CPMAddPackage` block uses the tag archive URL with
`URL_HASH SHA256=…`, a `CUSTOM_CACHE_KEY` pinned to the version so the
committed `vendor/etc/` path is identical with and without credentials, and an
`HTTP_HEADER "Authorization: Bearer $ENV{GITHUB_TOKEN}"` argument spliced in
only when the environment provides a token
(`GITHUB_TOKEN=$(gh auth token) cmake --preset debug`). Day-to-day configures
read the committed vendor tree and touch no network, preserving hermetic
builds. `etc`'s top-level CMakeLists detects subdirectory consumption and adds
only its library targets; the parent supplies the toolchain, the
`import std;` opt-in, and the shared spdlog/simdjson dependencies, which stay
pinned to the same versions in both projects.

## Alternatives considered

- **Keep the first-party modules.** Rejected: `centurion.error` is already a
  byte-level copy of `etc.error`, and the schema/loader partitions are
  near-copies; maintaining parallel evolution of shared infrastructure invites
  silent drift with no product upside.
- **Copy `etc` sources into `src/lib/` instead of vendoring.** Rejected: loses
  upstream lineage and upgrade path, and turns every upstream fix into a
  manual diff-and-port exercise.
- **Git submodule or `GIT_REPOSITORY` fetch.** Rejected: violates the
  archives-only vendoring convention (pinned, integrity-checked, hermetic).
- **Public mirror or release-asset upload to sidestep authentication.**
  Rejected: adds release-engineering surface for no gain; the token is needed
  once per upgrade, and the committed vendor tree keeps everyone else offline.
- **Adopt only the drop-in modules (error/log) and keep argparse/CLI11.**
  Rejected as an end state: the argparse facade's own stated intent was to be
  swappable, `etc.argpcli` removes a third-party dependency entirely, and the
  post-parse glue is small. The migration is sequenced so the drop-ins land
  first, but the decision covers the full set.

## Consequences

- One canonical `basic_error` carrier (`etc::basic_error`) across the
  codebase; `etc.config`/`etc.json`/`etc.log` share it natively.
- Roughly 660 lines of duplicated schema/loader code, seven duplicated JSON
  escapers, the CLI11 dependency, and the argparse facade are deleted;
  `vendor/` gains the `etc` tree and drops CLI11.
- Centurion binds to `etc`'s API surface; upstream breaking changes arrive
  through version bumps of the vendored archive and are absorbed at upgrade
  time, gated by the same hash-pinning workflow as every other dependency.
- Upgrading `etc` (and initially vendoring it) requires read access to the
  private repository and an exported `GITHUB_TOKEN`; plain builds do not.
- The behavioral deltas adopted with `etc`: config float parsing rejects
  non-finite values; JSON parses needing big-integer tolerance must opt in via
  `parse_options`; `--port`-style narrow-integer range enforcement moves from
  the parser (CLI11) into the consumers' post-parse layer.
