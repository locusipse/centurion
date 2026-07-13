# 0004 — Container-namespace bind for the loopback TCP listener

- Status: accepted
- Date: 2026-07-12

## Context

[ADR-0003](0003-containerized-dev-stack-topology.md) put the loopback TCP
listener behind a `127.0.0.1:${CENTURION_PORT:-47932}:47932` compose port
mapping, on the stated assumption that a host-side published port reaches a
strictly-loopback-bound process inside the container. Cycle A's
implementation (`centurion::service::tcp_listener`) binds `127.0.0.1` with no
address parameter anywhere in its API "so a non-loopback or public bind is
impossible by construction," and flagged the resulting contradiction rather
than resolve it unilaterally: Docker's published-port mechanism works by
DNAT'ing the host port to the container's *routable* network-namespace
interface, not to `127.0.0.1` inside that namespace. A process that binds
strictly to `127.0.0.1` inside a container is reachable from other processes
in the *same* network namespace (same container, or `network_mode:
container:`) but not through a compose `ports:` mapping from the host.

This is a real conflict between two things this project holds simultaneously:

- The listener's "loopback bind is impossible to widen" invariant, which
  exists so the dev-stack transport is never accidentally exposed off-host
  (tech-spec 468, test-spec 470 "the TCP listener binds loopback only and
  refuses non-loopback binds").
- The product requirement that a host-built `centurion` CLI reach the
  containerized `centuriond` over the compose-published port (ADR-0003's
  "Loopback TCP is the sole cross-boundary transport").

Both cannot be true of a single unconditional bind address. The daemon's
in-container healthcheck (task `daemon-healthcheck`) does not need this
decision — a `HEALTHCHECK` command executes inside the *target* container's
own network namespace, so it reaches a strictly-loopback-bound listener
through `127.0.0.1` regardless of how (or whether) this ADR widens the bind
for host reachability. Only the host-CLI-to-container path is blocked without
a decision here.

## Decision

The daemon's namespace bind is controlled by one explicit, environment-only
opt-in, read directly by `centuriond` at startup and never exposed as a CLI
flag or a `~/.centurion/config` setting:

- **Default (native/host runs, and any container run that does not set the
  variable): bind `127.0.0.1` strictly**, exactly as ADR-0003/cycle A
  implemented it. There is no flag, config key, or code path that widens this
  bind for a host-run or bare `centuriond` invocation. This preserves "a
  non-loopback or public bind is impossible by construction" for every
  invocation shape except the one below.
- **Container-only opt-in: `CENTURION_CONTAINER_BIND=1`.** When this
  environment variable is set to `1`, `centuriond` binds its loopback TCP
  listener to `0.0.0.0` *within the container's own network namespace*
  instead of `127.0.0.1`. `compose.yaml` sets this variable on the
  `centuriond` service only — it is container-orchestration plumbing, not a
  documented `centurion` CLI or `~/.centurion/config` surface, so an operator
  cannot widen a host-run daemon's bind by discovering a flag.
- The host side of the topology is unchanged: `compose.yaml` still publishes
  `127.0.0.1:${CENTURION_PORT:-47932}:47932`, pinning the *host* socket to
  loopback. Combined with the in-namespace `0.0.0.0` bind, the full path is:
  host `127.0.0.1` → Docker DNAT → container's routable interface → daemon
  listener bound to every interface in that (single-container, non-routed)
  network namespace. The listener is never reachable on a public host
  interface, because the host-side pin is what a remote client would actually
  connect to, and that pin stays loopback-only.
- `centurion::service::tcp_listener::config` gains one boolean,
  `bind_all_interfaces_` (default `false`), set by `centuriond` from the
  environment variable above and by nothing else. The listener's public API
  still has no address *parameter* — the choice is a closed boolean the
  daemon computes from an environment variable it alone reads, not a general
  bind-address surface.

## Alternatives considered

- **In-container loopback-forwarding sidecar (e.g. `socat` relaying a
  routable port to `127.0.0.1:47932`).** Rejected for this slice: an extra
  process and image dependency to solve a problem a one-line conditional bind
  already solves, and it moves the "is this exposed off-host" question into a
  second process's configuration instead of the daemon's own opt-in.
- **`network_mode: host` (or `network_mode: "service:centuriond"` for a
  sidecar) so the container shares the host's loopback namespace.** Rejected:
  host networking removes the container network boundary entirely (every
  container port becomes host-reachable, not just this one), is unavailable
  on Docker Desktop for Mac in the way it works on Linux, and is a much
  bigger blast-radius change than this feature needs.
- **Always bind `0.0.0.0` in the container, with no opt-in flag.** Rejected:
  collapses "container run" and "host run" into one code path with different
  safety properties depending on which compose wiring happens to be present,
  and removes the "impossible by construction" invariant for every deployment
  shape, not just the containerized one this ADR is scoped to.
- **A `~/.centurion/config` setting or `centuriond` CLI flag to widen the
  bind.** Rejected: that turns "loopback-only by default" into an
  operator-discoverable, host-runnable widening switch, exactly the surface
  ADR-0003 and the listener's own doc comments promise does not exist.

## Consequences

- `centurion::service::tcp_listener.hpp`'s "there is no surface to request a
  non-loopback bind" doc comment is narrowed to describe the *public API*
  (still true: no address parameter exists) rather than the *daemon's*
  behavior (now conditionally `0.0.0.0`-in-namespace under the one env-only
  opt-in). Both are documented at their respective layers so the invariant
  is not misread as absolute.
- `docker compose ps` can report `centuriond` healthy via an in-container
  socket-accept healthcheck without depending on this decision (see
  "Context"), and a host `centurion run start`/`run watch` against the
  compose-published port becomes possible now that the container's bind and
  the compose port mapping actually compose.
- A host or bare (non-compose) `centuriond` invocation is unaffected: without
  `CENTURION_CONTAINER_BIND=1` in its environment, it binds `127.0.0.1`
  exactly as before this ADR.
- If a later remote/TLS control-plane skeleton needs a routable bind outside
  a single Docker network namespace, that is a new decision (a public bind
  needs the authenticated-principal and TLS work GAP-007 describes) — this
  ADR does not extend the opt-in beyond one container's own namespace, and it
  is superseded rather than reinterpreted if that later work needs a wider
  surface.
