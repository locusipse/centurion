# 0007 — Installed bundle and persistent-state layout

- Status: accepted
- Date: 2026-07-13

## Context

The development stack is currently launched from a source checkout. Its
Compose file builds `centuriond` from that checkout, reads the CLIProxyAPI
configuration from `dev/cliproxyapi/`, and stores CLIProxyAPI authentication
and logs in Docker named volumes. The Linux CLI export also defaults to a
checkout-local build directory. Those paths are suitable for development but
do not define an installation that can run after the checkout moves or is
removed.

[ADR-0003](0003-containerized-dev-stack-topology.md) established the container
boundary, the host-native CLI requirement, `~/.centurion/` compatibility, and
the daemon-owned SQLite named volume.
[ADR-0006](0006-container-runtime-identity.md) established non-root daemon
execution, host-compatible ownership, and bounded validation of the daemon
configuration bind and database volume. Neither ADR defines an installed
bundle, an upgrade transaction, or operator-visible CLIProxyAPI persistence.
The provider responsibility boundary in the technical specification also
requires CLIProxyAPI, rather than Centurion, to select and refresh raw provider
credentials.

An installation must therefore separate replaceable release assets from
persistent operator state, survive ordinary stack shutdown and upgrades, and
fail safely when filesystem objects at security-sensitive paths are not what
the installer expects.

## Decision

### Installation and state layout

The per-user installation root is `~/centurion`. Its stable layout is:

```text
~/centurion/
├── current -> releases/<git-sha>/
├── releases/<git-sha>/
│   ├── bin/centurion
│   ├── lib/
│   ├── release.json
│   ├── compose.yaml
│   └── bin/centurion-stack
└── cli-proxy-api/
    ├── config.yaml
    ├── auth/
    └── logs/
```

Release directories are immutable installed assets. `current` is the single
installer-managed selection pointer and is the path operators place on their
`PATH` (`~/centurion/current/bin`). The stack launcher resolves its Compose
assets from the selected release, not from its invoking working directory.
The installed Compose bundle uses one release-independent project identity so
selecting a new release cannot create a parallel stack or a differently named
daemon database volume.
CLIProxyAPI configuration, authentication, and logs are stable state outside
the release directories and are bind-mounted respectively at
`/CLIProxyAPI/config.yaml`, `/home/cliproxyapi/.cli-proxy-api`, and
`/CLIProxyAPI/logs`. The configuration bind is read-only to the service;
authentication and logs are read-write service state. The installed
configuration sets `HOME=/home/cliproxyapi` and sets `auth-dir` to the same
absolute authentication mount target. It does not depend on root's home,
tilde expansion, or a container-default home directory to locate credentials.

The supported launcher runs CLIProxyAPI as a non-root identity whose writes
remain filesystem-owned by the invoking host user. On native Linux it supplies
that user's non-zero numeric UID and primary GID to the service; missing,
malformed, or root IDs fail before container creation. On Docker Desktop for
Mac it uses an installed, fixed non-zero container UID/GID rather than treating
macOS IDs as Linux IDs; Docker Desktop's bind translation keeps files created
through the mounts owned by the invoking macOS user. There is no root fallback
on either platform. Before Compose runs, the host-side launcher creates only
the missing `cli-proxy-api`, `auth`, and `logs` directories as the invoking
user, with owner-only permissions, and proves that the resulting bind sources
are writable by that user. A container entrypoint may validate these mounts
but must not recursively change their ownership or use a privileged
initialization phase to repair them.

`~/.centurion/config` and `~/.centurion/token` retain their existing paths,
formats, discovery precedence, and compatibility contract. They do not move
under `~/centurion`. The daemon SQLite database also remains in the
daemon-owned `centuriond-db` Docker named volume and is never converted to a
host bind mount.

CLIProxyAPI remains the only component that consumes, selects, refreshes, or
interprets raw provider credentials. Centurion, its installer, launcher, and
daemon must not read or copy credential contents from `cli-proxy-api/auth`.
Host filesystem ownership enables the invoking user to administer and back up
the tree; it does not transfer application-level credential authority from
CLIProxyAPI to Centurion. The installer may create and validate the
authentication directory but may not rewrite its contents.

### Image and host artifacts

The installer builds the daemon/runtime image locally from the invoking source
revision and tags it `centuriond:local-<git-sha>`. The installer treats that
tag namespace as immutable and rejects a tag already associated with different
image content, while recognizing that an engine operator can retag it outside
the installer.
Build inputs must correspond to that Git revision; the installer refuses a
dirty build-relevant checkout rather than labeling uncommitted content with a
commit-derived tag.
After the build, the installer obtains the engine's canonical content image ID
(`sha256:...`) and records both that ID and the human-readable tag in immutable
installed release metadata. The tag is only a discovery and diagnostics name;
tag equality is never proof of image identity.

The installed Compose file contains no `build` key, build context, Dockerfile
path, or other dependency on a source checkout. When the installed Compose
contract supports a local content-addressed image reference, its fully resolved
model uses the recorded `sha256:...` image ID directly. Otherwise it may name
the tag only under this mandatory launcher protocol: inspect the tag and
require its image ID to equal the release metadata; create or recreate the
daemon container without starting it; inspect the created container's image ID
and require it to equal that same recorded ID; and only then start it. The
post-create check closes a retagging race between preflight and creation.
Existing containers are subject to the same container-image check before the
launcher starts or accepts them. A missing image, an unresolvable tag, any ID
mismatch, or inability to inspect identity fails closed before the target
daemon runs; the launcher must never fall back to whichever content the tag
currently names. A release is not eligible to become `current` until its
recorded image and all installed assets are present and validated.

The CLI artifact is built for the host operating system. On Linux, the
container toolchain supplies the Linux executable and its pinned runtime
libraries; the executable remains beside the release's `lib/` directory with
the relative runtime lookup layout intact. On macOS, the installer uses the
pinned native Homebrew LLVM/libc++ toolchain and installs the native executable;
it must not install or attempt to run the Linux artifact. An installed release
is therefore host-specific even though its Compose topology is shared.

### Upgrade, rollback, and removal

Installation and upgrade are idempotent release transactions. The installer
constructs and validates a new release in a private staging directory, moves
the completed directory into `releases/<git-sha>`, and atomically replaces the
`current` selection pointer. Reinstalling the same revision verifies and
reuses the existing release and image. It does not regenerate operator
configuration, clear logs, reauthenticate providers, recreate
`~/.centurion`, or replace the daemon database volume.

The stable CLIProxyAPI tree and `~/.centurion` are never part of the release
swap. An installer may seed `cli-proxy-api/config.yaml` only when it is absent;
an existing configuration is operator state and is preserved. Interrupted
work before the selection swap leaves the prior release selected and runnable.
Incomplete staging directories may be removed on recovery after passing the
same path-safety checks used during installation.

Rollback selects a previously validated release and recreates the Compose
services from that release's recorded image ID, using the same exact-reference
or create-inspect-start protocol required for normal startup. The tag alone
cannot authorize rollback. Prior releases and their images remain available
until an explicit prune. Persistent configuration, provider authentication,
logs, the daemon token, and the database volume are shared across release
selection, so a release that introduces an incompatible state migration must
provide its own forward-recovery contract; switching the selection pointer
alone is not promised to reverse persistent-state changes.
If neither the previous nor the new release validates, recovery stops without
mutating persistent state and reports the failing path or missing image.

An ordinary stack `down` removes containers and networks only. It preserves
the CLIProxyAPI host state, `~/.centurion`, installed releases and images, and
the `centuriond-db` named volume. Pruning releases or images and purging
configuration, provider authentication, logs, or the daemon database are
separate destructive operations. They require explicit operator intent and
must identify the state being removed; a general uninstall or upgrade must not
imply a purge.

### Filesystem boundary

The installation and persistent-state roots are private to the invoking user.
`~/centurion`, `releases`, and `cli-proxy-api` state directories, including
`auth` and `logs`, are owner-only (`0700`). Secret-bearing regular files,
including CLIProxyAPI configuration and provider-authentication files, are
owner-only (`0600`). Executables may be `0755` and non-secret installed release
files may be `0644`, but no managed path may be group- or world-writable.
Existing `~/.centurion` and token validation continues to follow ADR-0006,
including its `0700` directory and `0600` token requirements.

Before creating, replacing, traversing, or deleting a managed object, the
installer validates each existing path component without following symlinks.
Directory positions must be real directories and file positions must be
regular files. FIFOs, sockets, devices, hard-linked files where a unique file
is required, and unexpected symlinks are rejected with an actionable
diagnostic rather than removed or rewritten. The sole allowed symlink is the
installer-owned `current` pointer; it must resolve directly to a validated
child of `releases` and is replaced atomically. The installer does not
recursively change ownership or permissions to make an unsafe tree pass.
CLIProxyAPI may update regular credential and log files during normal service
operation, but no Centurion component gains permission to inspect provider
credential contents.

The launcher applies the same no-follow, type, owner, and permission checks to
the CLIProxyAPI bind sources on every start, before testing invoking-user
writability or handing the paths to Compose. It rejects a bind root or child
that is a symlink, special file, not owned by the invoking user, inaccessible
to that user, or group/world-writable; it does not repair ownership, broaden
permissions, or substitute a root-owned directory. Centurion may inspect
filesystem metadata needed for these checks, but neither the installer nor the
launcher may open, parse, copy, log, or otherwise read raw files below `auth`.

### Relationship to earlier decisions

This decision extends ADR-0003's container topology from a checkout-bound
development stack to a per-user installed bundle. It preserves ADR-0003's
host-native CLI, `~/.centurion` compatibility surface, service transport, and
daemon SQLite named volume. It supersedes only ADR-0003's packaging assumptions
that Compose builds from the current checkout, the Linux CLI is exported into
a checkout-local directory, and CLIProxyAPI authentication and logs use Docker
named volumes.

This decision extends ADR-0006's guarded, host-compatible filesystem boundary
to the installation root and CLIProxyAPI host binds. It does not supersede
ADR-0006's daemon identity, privilege drop, bounded database-volume
initialization, token repair, or `~/.centurion` validation rules. The earlier
accepted ADR files remain unchanged; this ADR is the controlling decision for
the specific installed-layout and CLIProxyAPI-persistence portions above.

## Alternatives considered

- **Run the installed stack from a retained source checkout.** Rejected: an
  installation would remain coupled to mutable developer files, build context,
  and the checkout's location.
- **Publish or use a mutable daemon image tag.** Rejected: no release registry
  exists yet, and a mutable tag makes rollback and diagnosis dependent on
  external or overwritten content.
- **Keep CLIProxyAPI authentication in a Docker named volume.** Rejected: the
  provider login state remains hidden from the installation lifecycle and is
  too easy to conflate with disposable Compose state. A protected stable host
  bind makes its persistence and backup boundary explicit without giving
  Centurion ownership of the credentials.
- **Move all state under `~/centurion`.** Rejected: moving
  `~/.centurion/config` or `~/.centurion/token` would break the public
  compatibility and endpoint-discovery contract, while moving SQLite onto a
  host bind would violate the WAL safety boundary in ADR-0003.
- **Replace files in one mutable installation directory.** Rejected: a partial
  copy can mix binaries, libraries, Compose assets, and image references from
  different revisions and provides no reliable rollback point.
- **Delete persistent state during ordinary shutdown or uninstall.** Rejected:
  provider reauthentication and durable-run loss are destructive outcomes and
  require an operation that names that intent explicitly.

## Consequences

The installed stack can start without its source checkout and can return to a
previous installed revision without reconstructing release artifacts. Upgrades
have one atomic selection point and preserve operator-owned state by default.
Provider credentials and logs become visible host paths that operators can
back up, while their contents remain outside Centurion's authority.

The installer and launcher become security-sensitive components. They must
enforce content-addressed image identity, host-specific runtime and CLI
selection, filesystem type and permission checks, and release validation
before selection. Stable state shared across releases also means future
incompatible configuration, credential, or database changes require explicit
migration and recovery decisions; an atomic bundle swap cannot by itself make
state schemas reversible.

The installation consumes disk for retained release directories and local
images until the operator explicitly prunes them. CLIProxyAPI auth and logs no
longer follow Docker named-volume administration, while the daemon database
intentionally still does; backup and purge tooling must treat those two
persistence mechanisms separately.
