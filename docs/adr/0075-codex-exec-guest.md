# 0075 — Qualify one Codex activity in a separate guest

- Status: accepted
- Date: 2026-12-07
- Author: Codex
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: Workspace operator approved the Codex-specific guest profile and one authenticated Impulsor activity following the disposable sandbox conformance run.

## Context

The pinned Codex CLI uses bubblewrap for workspace-write execution. Docker's builtin filter refuses its nested namespace setup. A disposable guest passed read-only and workspace-write checks with the [pinned Moby profile](https://github.com/moby/profiles/blob/a0fa70805f742f7da15b367770d802ea2a86c68b/seccomp/default.json) extended for this setup.

## Decision

Use a separately named Codex exec guest. Bind its full ID, image, existing Colours isolation settings and the digest of Docker's reported security options to the host launch. Only this guest can select the qualified filter. Keep the unprivileged user, dropped capabilities, temporary filesystem, read-only root and no-new-privileges setting. The first live command runs the frozen red-notes task once through the existing capability and checks the fixture after the process exits.

## Consequences

A changed filter or Docker serialization requires fresh qualification. The fixed live task uses the metadata-only recording policy. A disposable guest and a fresh evidence directory isolate each dispatch.
