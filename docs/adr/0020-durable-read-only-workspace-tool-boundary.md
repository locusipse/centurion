# 0020 — Durable read-only workspace tool boundary

- Status: accepted
- Date: 2026-07-16

## Context

Centurion's first workspace-backed model tool must let an interactive or
workflow-started agent read an explicitly registered project file, survive a
daemon restart, and continue from the exact recorded result. The installed
stack must expose an operator-approved host directory inside the daemon before
the daemon can open it. A container mount, however, is process visibility, not
model authorization. Treating an installed read/write bind as a model grant
would expose capabilities before Centurion had accepted and implemented them.

The CLI and TUI are protocol clients under ADR-0010 through ADR-0013. They may
select and render daemon-owned state, but they cannot resolve workspace paths,
open files, or execute workflow tools. ADR-0015 also establishes that a
committed external result must have one canonical content authority and be
reused after recovery rather than reconstructed from redacted audit data.

The data model already names `workspaces`, `workspace_grants`, `tool_calls`, and
`tool_call_attempts`. Extending those entities avoids a chat-only registry or a
second agent tool ledger that could diverge from workflow execution. This
decision freezes the security, mapping, durability, and recovery boundary
before schema, wire, stack, executor, model-loop, or client implementation.

## Decision

### Workspace and mount authority

A workspace is a stable daemon-owned identity for one operator-approved
canonical root and revision. Authority is explicit: neither the daemon's nor a
client's current directory registers, selects, or grants a workspace. An agent
session receives either no workspace tool or a snapshot tied to one selected
workspace identity, revision, owner grant, and frozen limits.

In the installed topology, `centurion-stack workspace add/remove` is the sole
authority that changes host-path mappings and daemon registration. Under its
ownership lock, the stack:

1. canonicalizes and validates the exact host directory;
2. stages an owner-only mapping with a stable workspace identity;
3. renders one structured long-form read/write bind to
   `/workspaces/<workspace-id>`;
4. verifies from resolved Compose JSON that source and target round-trip
   exactly;
5. recreates the daemon and waits for readiness; and
6. idempotently registers or releases that identity through the daemon.

Mappings are sorted by workspace identity and paths are data, never shell input
or interpolated short-form mount syntax. NUL, duplicate targets, or a value that
cannot round-trip fails before the running stack changes. Add and remove are
durable resumable operations. Failure performs bounded compensation: restore
the prior owner-only mapping, recreate the prior healthy Compose model, and
restore the prior registration state. The durable request outcome retains both
the primary and compensation result and never reports success for a half-mapped
workspace. Removal is rejected before mount mutation while an active turn or
selection depends on the workspace.

Host-native registration uses the same daemon workspace identity, canonical
root, revision, grant, and lifecycle rules without a Compose mapping. It cannot
mutate an installed stack's mounts.

### Capability and execution boundary

Mount access does not confer model authority. The initial compiled registry has
one definition, `workspace.read_file.v1`, with effect class
`idempotent_read` and capability `filesystem.workspace.read`. This decision
exposes no write, shell, Git, process, network, environment, credential, secret,
or dynamic-loading tool. A reviewer or other role may receive an empty snapshot
even when its selected workspace is mounted read/write.

The immutable per-agent snapshot freezes the definition/schema hash,
implementation version, workspace and grant revision, capability, and lowered
limits. Version 1 permits at most eight sequential calls and eight model
continuations per turn. Its defaults are a 4 KiB canonical relative path,
256 KiB of read bytes, a 384 KiB serialized result, a ten-second read deadline,
and one-second blocking-queue admission. Policy may lower but cannot raise
these values after admission.

Only the daemon executes tools. Interactive chat and workflow-started model
activities use the same registry, snapshot, authorization, logical-call ledger,
and executor. The CLI/TUI conveys selection intent through the versioned daemon
contract and renders bounded status; neither it nor the Lua host opens a file.

### Race-resistant file access

`workspace.read_file.v1` accepts a UTF-8 relative path and optional byte range.
It rejects absolute paths, parent traversal, NUL, invalid UTF-8, and arguments
outside frozen bounds before dispatch. Starting from an already-open registered
root, the executor opens every component relative to the previous directory
handle without following symbolic links. Opened handles, not a check-then-open
pathname, enforce containment, so rename, replacement, and symlink races cannot
redirect the read outside the root.

Only regular files are readable. Directories, devices, FIFOs, sockets, missing
targets, permission failures, revision mismatches, and over-limit metadata or
content produce stable bounded failures without absolute paths or file bytes in
diagnostics. The canonical result records normalized relative path, requested
and actual byte range, truncation, content encoding, content, and SHA-256. Valid
UTF-8 bytes use `utf8`; binary bytes and ranges splitting a code point use
lossless `base64`.

Reads run on the daemon-owned bounded blocking pool. No SQLite transaction,
mutex, coroutine-frame-only authority, or borrowed request state crosses the
filesystem operation. Telemetry may include stable IDs, versions, the path
hash, sizes, latency, and failure class, but never raw arguments, content,
absolute host paths, secrets, or provider-private reasoning.

### Canonical durable entities

The implementing reversible migration evolves the canonical model:

- `workspaces` gains reusable registered-root identity, canonical host and
  daemon paths, mount mode, revision, lifecycle, and optional run ownership
  while retaining checkout/worktree compatibility;
- `workspace_grants` carries owner-principal authorization and the canonical
  `filesystem.workspace.read` scope;
- `console_session_workspaces` binds a console to one authorized workspace
  revision and cannot change beneath an active turn;
- `tool_definitions`, `agent_tool_snapshots`, and their ordered entries record
  the compiled definition and grant evidence presented to a model;
- `tool_calls` remains the provider-neutral logical-call authority and gains
  agent/model/workspace/snapshot lineage, normalized arguments, generation,
  provider provenance, dispatch evidence, and a single terminal result; and
- `tool_call_attempts` remains bounded dispatch/reconciliation history.

No parallel `agent_tool_calls`, `agent_tool_results`, chat-only workspace, or
client-owned result entity is permitted. Provider call IDs are provenance, not
logical identity. A logical call is unique by stable call key within its agent
session, and provider retries resolve to it rather than admitting a duplicate.

These are target-schema commitments. Acceptance changes no table and advertises
no capability. The schema remains design-only until a reversible migration,
repository invariants, and migration round-trip tests land.

### Durable call and recovery boundary

The sequential daemon-owned model/tool loop durably advances through
`model_pending`, `model_streaming`, `tool_call_accepted`, `tool_pending`,
`tool_dispatched`, one terminal `tool_succeeded` or `tool_failed`, and then
`model_pending` or `completed`. A complete known call with schema-valid bounded
arguments is admitted before filesystem dispatch. Partial, conflicting,
unknown, unauthorized, parallel, or over-budget calls fail without execution.

Dispatch and terminal result are separate transactions. Terminal commit is
generation-fenced and single-assignment; the canonical success or deterministic
failure is stored exactly once in `tool_calls`, with attempts retaining bounded
dispatch evidence. Cancellation before dispatch records terminal cancellation
without reading. After dispatch, cancellation increments the authoritative
generation; a late result cannot become model context and is retained only as
redacted audit evidence.

Recovery follows these rules:

- before admission, replay may reproduce and admit the call;
- after admission but before dispatch, the pending call may dispatch;
- after recorded dispatch but before terminal commit, recovery classifies the
  attempt as ambiguous and fails closed; version 1 does not automatically
  repeat the read despite its idempotent effect class;
- after terminal commit, every resume reuses the exact canonical result and
  never opens the file again; and
- during continuation, the next model request is rebuilt from the frozen tool
  snapshot, accepted assistant call, and exact durable result.

A later explicit reconciliation policy may permit a new fenced attempt for an
ambiguous idempotent read, but it must preserve the same logical-call identity
and cannot overwrite a terminal result. Unavailability or revision mismatch
fails only the affected call and does not disable other daemon operations.

Successful results contain workspace bytes. They follow transcript/tool-output
sensitivity and the explicit archive/retention lifecycle. They are not
implicitly pruned while referenced by a live run/session, replay lineage,
export, or audit hold. Redaction applies to logs and failures, not to the exact
canonical bytes required for continuation.

## Alternatives considered

- **Mount installed workspaces read-only.** Rejected because the stack owns a
  read/write project mount for later capability-gated tools; model authority
  must remain narrower than process visibility.
- **Let the CLI mount, resolve, or read workspace paths.** Rejected because it
  would make client lifetime and filesystem access part of workflow execution.
- **Infer authority from cwd or any process-visible mount.** Rejected because
  ambient visibility cannot prove principal, selection, revision, or grant.
- **Validate a canonical string and then open it normally.** Rejected because a
  symlink or replacement race can invalidate the containment check.
- **Add chat-specific workspace and result tables.** Rejected because chat and
  workflow activities share one authorization and replay contract.
- **Automatically repeat every interrupted read.** Rejected because recorded
  dispatch without a result is ambiguous.
- **Persist only a digest or redacted result.** Rejected because continuation
  requires exact bytes and must not reopen a changed file.

## Consequences

An installed read/write mount can coexist with a strictly read-only model
surface, and every workspace choice is explicit and attributable. Stack
add/remove must implement a resumable compensated lifecycle. File access
requires handle-relative platform primitives and adversarial race fixtures
rather than lexical checks alone.

Schema, registry, service, wire, stack, executor, model-loop, client, retention,
and fault-matrix tasks must implement this contract before advertising the
workspace-tool capability. Compatibility tests must freeze additive wire field
numbers and the exact tool definition. Crash tests must cover admission,
dispatch, terminal commit, and continuation and prove a committed result is
never reread.

This ADR accepts only the first registered, bounded, read-only workspace-tool
slice. It does not implement that slice; introduce a write-capable tool; close
the broader tool-sandbox, remote authorization/workspace, artifact-transfer,
or general multi-turn/fallback gaps; or authorize shell, Git, process, network,
environment, credential, secret, or plugin access.
