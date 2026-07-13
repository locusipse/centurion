# 0003 — Containerized development-stack topology

- Status: accepted
- Date: 2026-07-11

## Context

The development stack today runs CLIProxyAPI in a container (`compose.yaml`)
while `centuriond` and the `centurion` CLI are built and run on the macOS
host. [ADR-0002](0002-libuv-libcurl-runtime-topology.md) already anticipated
"the later Linux container" when it selected libuv so one runtime spans both
platforms. The next packaging step is a containerized `centuriond`, so the
whole dev stack starts with one `docker compose up` and the same image can
later serve CI and remote deployment.

Constraints that shape the topology:

- The terminal CLI under construction (M3) is embedded: it opens the SQLite
  database directly. SQLite WAL coordination relies on shared memory-mapped
  files; sharing one database file across the Docker Desktop VM file-sharing
  boundary (virtiofs) is unsupported and corruption-prone. A host CLI must
  reach a containerized daemon through a service transport, never through the
  database file.
- Unix-domain sockets across Docker Desktop bind mounts are unreliable on
  macOS; loopback TCP is the dependable cross-boundary transport for the dev
  stack.
- The build toolchain is deliberately pinned (Homebrew clang + libc++,
  `import std;`, CMake 4.3, Ninja). A container image needs an equivalent
  Linux toolchain stage. The committed `vendor/` tree keeps the container
  build hermetic: configuring touches no network.
- A binary built inside the container is a Linux binary; it cannot serve as
  the macOS host CLI.

## Decision

- `centuriond` gains a multi-stage Linux Dockerfile: a toolchain stage
  providing LLVM clang + libc++ at the pinned language level, and a minimal
  runtime stage carrying the daemon binary. The daemon joins `compose.yaml`
  as a service beside CLIProxyAPI.
- The host-built `centurion` CLI reaches the containerized daemon over a
  minimal loopback TCP slice of the `centurion.v1` service transport. The
  embedded `--database` mode remains for host-local operation and tests.
- The SQLite database lives in a named volume owned by the daemon container.
  It is never bind-mounted to the host and never opened by a second process
  across the VM boundary; host access to durable data goes through the
  service API or the backup/export commands (GAP-014).
- `~/.centurion/` is the host-side configuration and credential directory,
  bind-mounted into the daemon container. Defining the configuration- and
  data-directory layout (GAP-011/GAP-019) is part of this slice, not deferred.
- Delivering the container-built CLI through a mapped volume is supported
  only for Linux hosts. macOS hosts build the CLI natively with the existing
  toolchain.

## Alternatives considered

- **Bind-mount the database and keep the embedded host CLI.** Rejected: WAL
  shared-memory semantics do not survive virtiofs; this is the one topology
  with a plausible corruption path.
- **Unix-domain socket shared through a bind-mounted directory.** Rejected:
  historically broken or unreliable on Docker Desktop for Mac; TCP loopback
  is boring and works.
- **Containerized CLI as the primary interface (`docker compose exec`).**
  Rejected as primary UX: TTY awkwardness, host path mismatches, and startup
  latency. It remains useful for in-container smoke tests.
- **Keep the daemon on the host permanently.** Rejected as the end state: a
  Linux image is needed for CI and remote deployment regardless, and the
  container is a natural candidate for the GAP-005 tool sandbox.

## Consequences

- A minimal TCP transport slice moves ahead of the fuller Phase 2 socket
  deliverable. It binds to loopback only, and the authenticated request
  ledger applies to it like any other transport.
- Inside compose, the daemon reaches CLIProxyAPI by service hostname — the
  explicitly configured trusted-Compose-hostname profile anticipated by
  ADR-0002 (the first transport slice is numeric-loopback only) must be
  implemented as part of this work.
- The Linux toolchain stage is a real workstream; its payoff is shared with
  CI, which reuses the same image.
- The daemon container becomes a candidate answer to GAP-005's platform
  sandbox question for tool execution. That is a separate follow-up decision;
  this ADR does not decide it.
- `~/.centurion/` becomes a public, documented surface (configuration,
  credentials, CLI endpoint discovery) and must stay compatible thereafter.
