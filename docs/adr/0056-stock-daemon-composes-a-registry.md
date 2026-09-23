# 0056 — A bundle-serving daemon composes an extension registry

- Status: accepted
- Date: 2026-09-22
- Author: Claude Code agent, Centurion task:6912
- Accepted-by: Claude Code agent, Centurion task:6912
- Accepted-on: 2026-09-22
- Ratification: self

## Context

[ADR-0055](0055-configured-bundle-directory.md) let the stock daemon INSTALL a
bundle from a configured directory, so a consumer that ships no C++ can offer
workflows. It does not let one RUN.

[ADR-0052](0052-host-composed-extension-runtime.md) makes the whole
contract-resolving composition — recording contracts, adapting them, and
registering the `lua-5.5-v3` evaluator (and, since
[ADR-0054](0054-journaled-lua-liveness-holds.md), `lua-5.5-v4`) — conditional on
`runtime_configuration::extensions_` being set, and states plainly that when it
is unset "**none** of that happens". `extensions_` is set in tests and in the
consumer fixtures; `src/cmd/daemon` never sets it.

The result was measured against v0.1.0-alpha.2, from a consuming client:

- the daemon installs and publishes the configured bundle,
- it advertises it through `ListWorkflowBundles`,
- it ADMITS a `StartBundleRun` — `workflow_runs` gains a row at `runnable`,
- and it never evaluates it. The run stays runnable, no `activity.scheduled` or
  terminal event is ever committed, and the host retires on idle grace as
  though nothing were pending.

That is the worst shape a failure can take: every observable step succeeds, and
the work silently does not happen. A caller following the run sees a legitimate
non-terminal status forever.

## Decision

A daemon configured with `bundles_dir` composes an
`extension::registry` and hands the runtime a share of it, exactly as an
embedding host does.

### The registry is empty, and that is sufficient

This daemon implements no extension contract of its own, so it registers
nothing into that registry. The composition gate is on the registry EXISTING,
not on its contents: with an empty one, `record_contract_ids` returns an empty
map, the adaptation loop does nothing, and both contract-resolving Lua
evaluators are registered. A workflow that schedules no activity — which is
what a config-installed bundle carries until Centurion ships stock activity
contracts — then evaluates and completes.

A workflow that DOES name a contract nobody implements fails to resolve it.
That is a visible, diagnosable refusal naming the contract, and it is strictly
better than the run never being evaluated at all.

### Gated on `bundles_dir`, not composed unconditionally

ADR-0052 argues against advertising a contract-resolving version a host can
dispatch nothing through: it turns "this host does not speak that version" into
"this host speaks it and refuses everything". That argument is why this is
gated rather than always on. A daemon that serves no bundles keeps its previous
composition byte for byte, so nothing changes for a console-only deployment;
a daemon that was asked to serve bundles has been asked, by configuration, to
run their Lua.

### The narrowed claim filter is safe here

Setting `extensions_` also narrows the activity worker's `resolvable_contracts_`
to exactly the recorded contract ids — an empty list for an empty registry. The
durable filter is `contract_id IS NULL OR contract_id IN (...)`, and the
daemon's own stock activities are registered directly rather than through a
contract, so they carry a null `contract_id` and stay claimable. A
contract-pinned activity this host cannot resolve is not claimed, which is
ADR-0044's rule working as intended rather than a regression.

## Consequences

- A consumer that ships no C++ can now install a bundle AND have it run. The
  end-to-end path was verified from Planar: `submit` returns the workflow's
  result on stdout, exit 0, with the daemon's run `completed`.
- Whether the shipped daemon should register stock activity contracts — a
  `command.exec` a bundle could schedule — is deliberately NOT decided here.
  None exists in the library today, and adding one is an authorization
  decision (what a bundle may do to the host) that deserves its own ADR.
- `extensions_` remains host-owned and host-populated (ADR-0052). This decision
  changes who the host is for a shipped daemon, not the ownership rule.
