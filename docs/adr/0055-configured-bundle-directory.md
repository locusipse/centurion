# 0055 — A configured bundle directory installs bundles into the stock daemon

- Status: accepted
- Date: 2026-09-22
- Author: Claude Code agent, Centurion task:6718
- Accepted-by: Claude Code agent, Centurion task:6718
- Accepted-on: 2026-09-22
- Ratification: self

## Context

[ADR-0047](0047-host-installed-bundle-admission.md) fixes registration as a
host-process capability: `store::bundle_repository::install` is the only writer,
"an embedding host declares its bundles at startup", and a `RegisterBundle` RPC
was rejected because it would let anyone holding a transport credential install
arbitrary Lua into the execution authority.

That decision assumed the host is a C++ program the consumer writes — the shape
`tests/source_consumer/extension_fixture/host_main.cpp` demonstrates, where
`install_bundle()` is a function in the consumer's own `main`. Shipping
`centuriond` has no such step: nothing in its startup path installs a bundle,
so the stock daemon can serve `StartBundleRun` and `ListWorkflowBundles` while
its bundle catalog is permanently empty.

A consumer that ships no C++ against Centurion therefore cannot use bundles at
all. Planar is exactly that consumer: its decision 1075 says it links
`centurion::client` and nothing else, so every workflow it wants to run is Lua
it cannot install. The gap is not in Centurion's admission model — which is
complete — but in the absence of a host that applies it to files on disk.

## Decision

The stock daemon reads a **bundle directory** named by the closed configuration
key `bundles_dir` and installs what it finds there at startup, before it serves.

An empty or unset key installs nothing and is not an error: a daemon with no
bundle directory keeps exactly today's behaviour.

### A bundle is a directory with a manifest

Each immediate subdirectory of `bundles_dir` holding a `bundle.json` is one
bundle. The manifest is a closed object — an unknown key is refused, not
ignored, the same rule the daemon's own configuration schema applies — with
`schema_version`, `name`, `version`, `entry` (a Lua file resolved inside the
bundle directory), `engine_version`, `lua_version`, `input_contract` (an inline
object), and `authorized_principals`.

The directory is a *manifest* directory rather than a single file because a
bundle is source plus contract, and a workflow's Lua belongs in a `.lua` file
an editor and a linter understand, not inside a JSON string.

### The host computes both digests; the manifest never states them

`input_contract_sha256_` is the digest of the canonical contract text and
`source_sha256_` the digest of the entry file's bytes, both computed at load.
A manifest that could *state* a digest would be a manifest that can state the
wrong one, and the only thing a wrong digest can do is make two different
bundles look identical to the idempotence check.

### Installation is idempotent, and a redefinition is refused loudly

Every start installs and then publishes each bundle. ADR-0047 already decides
what that means: an identical frozen tuple returns the existing row, and a
changed one under the same `name@version` is refused as a redefinition. So a
restart against an unchanged directory is a no-op, and an edited workflow whose
version was not bumped fails startup rather than silently serving the old Lua.

### A malformed bundle fails readiness, naming the bundle

Any failure — unreadable manifest, unknown key, missing entry file, refused
redefinition, failed install — aborts startup with a diagnostic naming the
bundle directory. The daemon does not start degraded and serve a partial
catalog: a caller cannot tell "this bundle was never installed" from "this
bundle is not authorized for you" (ADR-0047 makes both `not_found`), so a
partially-installed catalog would surface as an authorization puzzle rather
than as the configuration error it is.

### Authorization still comes from the manifest, fail-closed

`authorized_principals` is carried through verbatim. An empty array remains
what ADR-0047 says it is: not a wildcard, but an inert bundle. Writing the set
into a file the daemon reads does not widen the grant — the file is host-side
configuration, written by whoever configures the daemon, exactly like the
credentials and the database path beside it. What it must never become is a
value a *caller* can influence, which is why this is a startup directory read
and not the `RegisterBundle` RPC ADR-0047 rejected.

## Consequences

- A consumer that ships no C++ can offer workflows: it writes Lua and a
  manifest, points `bundles_dir` at them, and starts the stock daemon.
- `centuriond` gains a startup dependency on the filesystem layout of that
  directory. It is closed and validated, and the failure mode is a refusal
  that names the offending bundle.
- Bundle *lifecycle* beyond install/publish — retire and uninstall
  ([ADR-0048](0048-bundle-admission-lifecycle.md)) — stays a host-process
  capability with no configuration surface. A directory describes what the
  host offers now; it does not express a retirement history.
- The command policy that plan 983 will project durably is deliberately not
  part of this decision: it has no table yet, and adding a second file format
  before its durable shape exists would fix the wrong contract.
