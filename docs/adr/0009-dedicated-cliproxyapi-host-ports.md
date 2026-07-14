# 0009 — Dedicated CLIProxyAPI API port and ephemeral OAuth callbacks

- Status: accepted
- Date: 2026-07-14

## Context

Centurion shares one installed CLIProxyAPI instance and authentication store
across its project scopes. Other independent projects on the same workstation
also embed their own CLIProxyAPI instances. The API endpoints already use
different host ports, but Centurion publishes all five provider-default OAuth
callback ports. That prevents an independent proxy from authenticating while
Centurion is running and unnecessarily reserves unrelated host ports.

The pinned `eceasy/cli-proxy-api:v7.2.65` image accepts
`-oauth-callback-port`, but that flag is not a uniform redirect override. An
image-level probe established that it moves the callback listener for every
provider while Codex still emits `http://localhost:1455/auth/callback` and
Claude still emits `http://localhost:54545/callback`; Antigravity alone changes
its emitted redirect. Without the flag, the pinned image's listener and
redirect agree on `1455` for Codex, `54545` for Claude, and `51121` for
Antigravity.

A scan of the operator's project Compose files and active listeners found
`18317` available for Centurion's API. Independent proxies currently use
`8317` and `8417` for their APIs. Port `18317` is below the host's ephemeral
range.

## Decision

Centurion's one long-lived shared CLIProxyAPI publishes only loopback host port
`18317` for the OpenAI-compatible API, targeting container port `8317`.
`CLIPROXYAPI_PORT` may override that default; the supported launchers validate
it as distinct from the resolved daemon port before invoking Compose.

Provider authentication is a one-shot lifecycle. The launcher records whether
the canonical proxy exists and is running, stops and removes that disposable
container so it cannot write the shared authentication tree concurrently, and
runs the pinned image against the same persistent configuration,
authentication, and log mounts. That one-shot container alone publishes the
actual provider-fixed loopback callback port (`1455`, `54545`, or `51121`) and
does not pass `-oauth-callback-port`. It occupies the canonical container name
and an authentication lock for the duration, preventing a supported concurrent
proxy or login lifecycle from acquiring the same state. Cleanup removes the
one-shot container and recreates/restarts the canonical proxy only if it
existed/was running before login, on success, failure, or a handled signal.
Before mutation, the launcher rejects a foreign collision at that predictable
name and proves the canonical container's Compose project/service labels. Each
one-shot receives a random ownership nonce; the launcher captures its exact
container ID after creation and removes only that ID after revalidating the
project, service, one-off, and nonce labels. If ownership cannot be proved,
cleanup leaves the container and lifecycle lock for inspection and does not
restore a second writer.

The callback behavior in this decision is proven only for
`eceasy/cli-proxy-api:v7.2.65`. Ordinary stack commands continue to support a
`CLIPROXYAPI_IMAGE` override, but `auth` rejects a different ambient override
before changing container state and explicitly selects the proven image. The
prior proxy state is restored only after the proven one-shot is gone: an
existing stopped proxy is recreated stopped, an existing running proxy is
recreated and started, and an absent proxy remains absent.

All Centurion project scopes continue to share the stable `centurion` Compose
project, proxy service, and `~/.centurion/cli-proxy-api/auth` tree. This
decision does not authorize multiple Centurion proxy writers against that
authentication tree. Independent projects retain separate Compose projects,
ports, configuration, and credential stores.

The previous provider-default host mappings (`8085`, `1455`, `54545`, `51121`,
and `11451`) are removed from Centurion. Containers remain reachable only on
numeric loopback host bindings.

## Alternatives considered

- **Publish every provider-default callback port.** Rejected because it blocks
  unrelated CLIProxyAPI stacks even when no Centurion login is in progress.
- **Run one CLIProxyAPI per Centurion project.** Rejected because Centurion
  project scopes are intended to share one authenticated provider gateway;
  concurrent refresh writers would also complicate credential ownership.
- **Share Centurion's proxy with unrelated products.** Rejected because it
  couples their lifecycle, API policy, logs, and credential authority.
- **Override every callback to one dedicated port.** Rejected because the
  pinned image changes Codex and Claude listeners without changing their
  registered redirect URIs, producing a login flow that cannot complete.
- **Use Codex device authorization.** Rejected for this change because it would
  silently replace the documented browser callback semantics for only one
  provider and would not solve Claude or Antigravity authentication.

## Consequences

Centurion and independent CLIProxyAPI-backed projects can keep their long-lived
API services running concurrently without competing for provider-default
callback ports. Centurion temporarily needs a provider's fixed callback port
only while that provider login is active; another process already using that
specific port causes the one-shot login to fail closed. The shared Centurion
model API is briefly unavailable if its canonical proxy was running when login
started, then returns to its prior state. A process killed with an unhandleable
signal may leave the authentication lock or one-shot container for explicit
operator inspection rather than guessing that no writer remains.
