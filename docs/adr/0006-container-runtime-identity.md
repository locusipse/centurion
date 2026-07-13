# 0006 — Host-mapped container runtime identity

- Status: accepted
- Date: 2026-07-12

## Context

[ADR-0003](0003-containerized-dev-stack-topology.md) makes
`~/.centurion/` a read-write bind mount shared by the host CLI and the
containerized daemon. The daemon creates `~/.centurion/token` with mode `0600`.
The current runtime image and Compose service run as root and mount that
directory at `/root/.centurion`. On a native Linux Docker host, a token created
that way is owned by host UID/GID `0:0`; the invoking user cannot read it, so
the host CLI cannot authenticate. Docker Desktop for Mac translates bind-mount
ownership through its VM and ordinarily presents a root container's write as a
file owned by the macOS user, which hides the Linux failure rather than solving
it.

Changing the daemon's process identity also affects the daemon-owned SQLite
named volume. A fixed image UID works only when it happens to match the Linux
host user, while an arbitrary host-mapped UID cannot write a mount point baked
for a different numeric owner. Existing installations may already contain a
root-owned database or token. Recursively changing arbitrary bind-mounted
content from a privileged entrypoint would be an unsafe expansion of the
container's authority, but failing without a diagnostic would strand an
otherwise recoverable development stack.

Neither accepted [ADR-0004](0004-container-namespace-bind.md) nor accepted
[ADR-0005](0005-durable-authenticated-request-ledger.md) decides operating
system identity, filesystem ownership, privilege dropping, or credential-file
repair. This is a security boundary and therefore requires an accepted decision
before the runtime image or Compose defaults change.

## Decision

The development-stack daemon uses a host-mapped numeric identity on native
Linux and runs `centuriond` without root privileges. The image supplies an
entrypoint with a narrowly bounded privileged initialization phase, followed by
an irreversible privilege drop and `exec` of the daemon:

- The supported Compose launcher exports the invoking Linux user's numeric UID
  and primary GID as `CENTURION_HOST_UID` and `CENTURION_HOST_GID`. Both values
  must be non-zero decimal identifiers. The entrypoint creates or updates one
  image-local account with those numeric identifiers, sets its home to
  `/home/centurion`, and starts the daemon with that UID/GID and no supplementary
  groups. The daemon process, its healthcheck probe, and operator-facing
  in-container daemon commands use the same unprivileged identity.
- `HOME` and the Centurion configuration path resolve to
  `/home/centurion/.centurion`; Compose mounts the host's `~/.centurion/` at
  that path. A token newly created by the daemon therefore remains mode `0600`
  and is owned by the invoking Linux UID/GID, so the host CLI can read the same
  credential without widening its permissions.
- The privileged initialization phase may create the named-volume root and
  change ownership of `/var/lib/centuriond` within the daemon-owned volume to
  the selected UID/GID. It may repair the ownership of the known database,
  WAL, and shared-memory files below that dedicated volume because ADR-0003
  assigns the volume exclusively to this daemon. It must reject symlinks and
  unexpected file types while doing so.
- The entrypoint never recursively changes ownership of the host configuration
  bind mount. It validates that the mount root is a real directory and that a
  pre-existing `config` or `token` is a regular file, not a symlink. If a token
  is already root-owned, mode `0600`, and otherwise passes the token-file
  validation contract, the entrypoint may change only that single file to the
  selected UID/GID. Any other inaccessible owner, unsafe mode, symlink, or
  unexpected type fails startup with a diagnostic naming the host-side repair
  command; it is not silently deleted, replaced, or made group/world-readable.
- On native Linux, starting the supported Compose stack without a usable
  invoking UID/GID fails before the daemon starts. The project does not guess
  `1000:1000`, because multi-user machines, rootless Docker, CI runners, and
  directory-service accounts routinely use other identifiers.
- On Docker Desktop for Mac, numeric host ownership is virtualized and does not
  represent the macOS account directly. The launcher selects the image's fixed
  unprivileged fallback identity and does not attempt to map macOS `id -u` or
  `id -g` into the Linux VM. The same `/home/centurion/.centurion` mount,
  non-root daemon, token mode, database volume initialization, port mapping,
  discovery, and healthcheck remain in effect. The Linux-only CLI artifact
  export policy from ADR-0003 is unchanged.
- The runtime image's default command goes through this entrypoint. Bypassing
  it is unsupported for the Compose development stack because doing so can
  reintroduce root-owned credentials or an unwritable named volume. The
  entrypoint accepts only the daemon command and the image's healthcheck mode;
  it is not a general root command runner.

This accepted ADR authorizes the corresponding Dockerfile, Compose, launcher,
tests, and user-documentation changes while requiring them to preserve the
bounded initialization and non-root steady-state invariants above.

## Alternatives considered

- **Keep the root daemon and relax the token to `0644` or a shared group.**
  Rejected: the token is a bearer credential and remains owner-only. Making a
  secret broadly readable hides the ownership defect by weakening the security
  invariant.
- **Use a fixed image UID/GID such as `1000:1000` everywhere.** Rejected:
  numeric ownership is the authorization boundary on Linux and host IDs are not
  portable. It also leaves fresh and existing named volumes owned by whichever
  identity initialized them first.
- **Set Compose `user:` directly to `${UID}:${GID}`.** Rejected as the complete
  solution: those shell variables are not reliably exported, Compose cannot
  derive the invoking IDs itself, and an arbitrary non-root process cannot
  initialize or repair a named volume owned by another prior identity.
- **Run a permanently root entrypoint or daemon and only `chown` the token
  after creation.** Rejected: the long-lived process would retain unnecessary
  privilege, and a crash between creation and repair would reproduce the
  unreadable credential.
- **Recursively `chown` both mounted trees on every start.** Rejected: recursive
  mutation of a host bind mount is too broad, can follow or encounter hostile
  filesystem structure, and may rewrite unrelated user-owned configuration.
- **Use Docker user-namespace remapping as the only answer.** Rejected as a
  project default: it is daemon-wide host administration, varies between Docker
  Desktop, rootful, and rootless installations, and cannot be required merely
  to run this Compose stack.

## Consequences

On Linux, token ownership matches the invoking user without weakening `0600`,
and the host CLI and daemon share one credential path. The daemon's steady-state
process has no root privileges. Fresh named volumes and known files from the
old root image remain writable after a bounded initialization, while suspicious
bind-mount state stops startup with an actionable error instead of being
silently rewritten.

The supported Compose invocation gains a small platform-aware launcher because
Compose alone cannot portably discover the invoking Linux identity. Direct
`docker compose up` is no longer the supported Linux path unless the required
identity variables are supplied explicitly. macOS retains Docker Desktop's
ownership virtualization and native CLI workflow, but now also runs the daemon
as an unprivileged Linux identity.

The runtime image contains minimal account/privilege-drop machinery and a
security-sensitive entrypoint that requires unit-style shell/config tests plus
container smoke tests. Those tests must prove the daemon PID and healthcheck are
non-root, a newly generated token is `0600` and readable by the mapped Linux
UID/GID, the named database volume survives a restart and remains writable, an
existing safe root-owned token is repaired narrowly, unsafe files fail clearly,
and the macOS Compose configuration remains valid without pretending macOS IDs
are Linux host ownership.
