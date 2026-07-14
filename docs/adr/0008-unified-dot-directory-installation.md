# 0008 — Unified dot-directory installation

- Status: accepted
- Date: 2026-07-14
- Supersedes: [ADR-0007](0007-installed-bundle-and-state-layout.md) for the installed-root and daemon-bind decisions

## Context

ADR-0007 separated the installed runtime at `~/centurion` from Centurion's
established user configuration at `~/.centurion`. Operator review selected one
private dot-directory instead. Combining those trees is convenient, but bind-
mounting the combined root into `centuriond` would also expose CLIProxyAPI's
raw provider credentials to Centurion, violating the existing credential-
authority boundary.

The combined root can also predate installation because native Centurion and
the development stack already use `~/.centurion/config` and
`~/.centurion/token`. Installation must preserve compatible files, create the
file bind sources Docker requires, and reject unsafe or malformed state before
building or selecting a release.

## Decision

The default per-user installation root is `~/.centurion`:

```text
~/.centurion/
├── bin -> current/bin
├── current -> releases/<git-sha>/
├── releases/<git-sha>/
│   ├── bin/centurion
│   ├── bin/centurion-stack
│   ├── lib/
│   ├── compose.yaml
│   └── release metadata
├── config
├── token
└── cli-proxy-api/
    ├── config.yaml
    ├── auth/
    └── logs/
```

`current/bin` remains the canonical executable path. The optional stable `bin`
symlink, when installed, points only to `current/bin`; no release or state is
stored through it. `CENTURION_INSTALL_ROOT` may still select an absolute
synthetic or administrative root, but default discovery is `~/.centurion`.

The pre-existing `config` and `token` paths retain their formats and precedence.
An existing valid file is preserved byte-for-byte. `config` must be a uniquely
linked, owner-owned regular file that is not group- or world-writable, contain one JSON object, and
contain at most one integer `port` from 1 through 65535. A missing `config` is
atomically initialized to `{}` with mode `0600`, which selects built-in
defaults. Malformed configuration is an installation and startup error; it is
never replaced or silently ignored.

`token` must be a uniquely linked, owner-owned `0600` regular file containing
exactly 64 lowercase hexadecimal characters, with an optional final newline
accepted for compatibility. A missing token is atomically initialized from a
cryptographically secure 256-bit random value with mode `0600`. An empty,
malformed, multiply linked, wrongly owned, or permissive token is rejected and
never regenerated over. Creation uses a private no-follow temporary file,
durability flush, no-clobber publication, and post-publication inode and mode
validation. The root and managed directories remain owner-only `0700`.

The installer may add `releases`, `current`, `bin`, the installation lock, and
`cli-proxy-api` children to an existing valid `~/.centurion` tree. It does not
move, rewrite, or reinterpret existing `config` or `token`, and it does not
import or delete the unmerged `~/centurion` layout. Upgrades from the prior
review design are exercised only against synthetic fixtures; an operator who
created that tree manually must migrate it explicitly.

The installed Compose model binds only these daemon files:

- `~/.centurion/config` to `/home/centurion/.centurion/config`, read-only;
- `~/.centurion/token` to `/home/centurion/.centurion/token`, read-write.

It must not bind `~/.centurion` itself or any `cli-proxy-api` path into
`centuriond`. CLIProxyAPI alone receives its `config.yaml`, `auth`, and `logs`
binds. CLIProxyAPI remains the sole reader and interpreter of raw provider
credentials; Centurion validates only filesystem metadata for that auth tree.

All other ADR-0007 contracts remain in force: immutable release transactions,
checkout independence, exact daemon image identity, stable Compose project and
database volume, non-root identities, persistent provider authentication,
ordinary non-destructive shutdown, explicit purge, guarded paths, and atomic
release selection.

## Alternatives considered

- **Keep `~/centurion` separate.** Rejected by operator preference; it creates
  two adjacent per-user locations for one installed product.
- **Bind the unified root into the daemon.** Rejected because it grants the
  daemon filesystem access to CLIProxyAPI provider credentials and logs.
- **Let the daemon create a missing token through a directory bind.** Rejected
  because the installed Compose security boundary requires file-only binds;
  the installer must materialize their sources safely first.
- **Replace malformed legacy files with defaults.** Rejected because it can
  silently change endpoint behavior or invalidate an existing bearer token.
- **Automatically copy the old review tree.** Rejected because ADR-0007's
  implementation was not merged or installed by this workflow, and an
  automatic cross-root migration would need a separate conflict and rollback
  policy.

## Consequences

Operators have one private Centurion directory and retain existing native CLI
compatibility. Installation into an already configured account is additive and
non-clobbering. Docker receives reliable file bind sources, while the daemon is
structurally unable to traverse provider authentication state.

The installer now owns secure initial creation and validation of the daemon
configuration and bearer token. Tests must cover existing-state preservation,
missing-file seeding, malformed-state refusal, file-only Compose mounts, and
the absence of any daemon mount sourced from the root or provider-auth tree.
