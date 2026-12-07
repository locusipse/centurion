# 0073 — Bounded Impulsor session calls

- Status: accepted
- Date: 2026-12-07
- Author: Codex, workspace work item 12
- Accepted-by: the owner
- Accepted-on: 2026-12-07
- Ratification: independent
- Ratification-evidence: the owner's instruction to merge and continue after being asked to approve the session contract in Centurion pull request #42

## Context

[ADR-0071](0071-the-session-capability-links-the-impulsor-library.md) places
the session capability in Centurion and its terminal implementation in
Impulsor. [ADR-0072](0072-whole-prompts-only-through-the-impulsor-capability.md)
uses that capability for whole prompts to vendor agents. The first acceptance
workflow runs Colours with interactive Codex, interactive Claude Code,
`codex exec` and `claude -p`. [Colours acceptance](../substrate-roadmap.md#colours-session-acceptance)

Impulsor's macOS backend and asciicast support have merged. Centurion still
needs a library-only build entry, and the current Impulsor spawn interface
takes a shell command string. A shared PTY stream also cannot preserve the
boundary between headless stdout and stderr.
[Impulsor local backend](https://github.com/locusipse/impulsor/pull/66) ·
[Impulsor session interface](https://github.com/locusipse/impulsor/blob/22bf3cf931b9ce76fde30916772f7a4ba25d70b2/src/session/session.cppm)

## Decision

**Dependency and platform.** Pin Impulsor as a first-party source submodule
under `extern/impulsor`, at a reviewed commit exposing its library-only entry
point. Centurion adds its engine once and builds Impulsor against the same
C++ toolchain. The Impulsor target excludes its orchestration, CLI and engine
submodule. Keep the engine's existing pin for this slice. Build and exercise
the live capability on macOS arm64 first. Other builds report the profile
unavailable before attempting a launch.

**Capability.** `session.run` v1 is a separate capability from the proposed
general `process.exec` in [ADR-0060](0060-process-execution-and-clock-capabilities-and-replay.md).
One call owns one terminal session for one task. The approved activity
supplies a vendor, mode, fixture reference, task reference and deadline. The
host resolves the fixture and immutable task and verifies the task digest.
The grant names allowed vendor/mode pairs, fixture roots and tasks authorized
for those fixtures. It caps time, output and recording size. The host chooses
the executable, argv, environment and permission profile. Workflows receive
no shell string, arbitrary launch flags or terminal handle. Profiles enforce
the fixture and tool restrictions they claim. A check of the starting
directory alone cannot establish that isolation.

**Input and completion.** Interactive profiles submit one task after detecting
the expected vendor's ready composer and seeing no pending prompt. They wait
for that task's observed turn and completion. Headless profiles supply the
initial task through the vendor's documented launch interface and use bounded
structured stdout for completion. Once a headless process starts, the
capability sends no terminal input. Route headless structured output through
a host-owned side channel with separate stderr or an equivalent vendor output
file. Keep terminal evidence separate from that result. Both modes stop the
activity on a permission or trust prompt, an unverified input surface, or a
deadline. The capability answers no prompt. Version 1 has no attach, reattach,
or general interactive input API.

**Effects.** Calls use `once`. In this first slice a Centurion-controlled
entry point freezes the acceptance workflow and grants `session.run` to it.
The generic CLI cannot acquire that grant. The pinned engine checks grants
at run scope and allows Lua to override the retry rule. Before exposing the
capability to arbitrary bundles, enforce the authorization and retry
constraints at the host or engine boundary. Report a
known post-launch outcome as a typed result, including blocked, timed out,
nonzero exit, and evidence failure. The engine attempts to settle the effect
before returning the value but can return the value when settlement fails.
The Centurion wrapper must verify the receipt through the host's effect
repository before reporting completion. A missing receipt or earlier
unsettled dispatch parks for review or fails an unattended run. If a running
receiver detects uncertainty after dispatch, it reports an `unknown`
terminal outcome and stops the activity without retry. An ordinary failed
effect row would allow the engine to retry.
Redispatch requires a new explicit run. The fixture tests must cover both a
failed settlement and the pinned engine's failed-row retry behavior.
[ADR-0064](0064-capability-call-retries-and-memoization.md) ·
[Pinned engine capability implementation](https://github.com/locusipse/centurion-engine/blob/511fb968b2bf61ed3e8f82b26f07840d93a7410c/src/capability/capability.cpp)

**Evidence and replay.** Return one bounded and sanitized receipt with
vendor, mode, outcome, timing and stable references to available evidence.
Use the same receipt as the recorded result for durable memoization. If a
run's capture policy keeps no receipt after restart, park or fail instead of
repeating the effect. The receipt's evidence references identify run-owned
files and their digests. Finalize the files before returning the result.
A crash between writing a file and recording
the result can leave an orphan and remains an ambiguous effect. Keep
credentials and raw prompts out of durable inputs. Redact terminal and
structured output before writing it or recording failures. Configure vendor
profiles to prevent raw transcripts and caches from bypassing that boundary.
An output echo can contain a prompt or secret even when input recording is
disabled. Add a redaction seam before using Impulsor's file recorder for
vendor output. Centurion cleans up the files and references under the run's
retention setting. [ADR-0065](0065-secrets-stay-out-of-lua-and-off-disk.md)

`run replay` checks the workflow history. For an acceptance run that exercises
the activity without a vendor, register a separate replay implementation of
`session.run`. It reads approved fixtures matched by contract version,
canonical input digest, task digest and stable fixture and profile identities.
It labels the result as replay and fails a miss without
starting a process. To inspect a captured screen, Impulsor replays the
asciicast bytes in its emulator. These paths have separate tests.

## Alternatives considered

- A packaged binary dependency would avoid an in-tree source build. Current
  Impulsor release archives expose the CLI but have no consumable C++ module
  target. Both repositories already build the first-party engine from source.
- Reusing `process.exec` for the four profiles would put persistent terminal
  behavior and input controls on an arbitrary process interface. A dedicated
  grant keeps the first capability small and explicit.
- Returning a generic live handle would allow multi-turn tasks but requires
  a session lifecycle, durable reattachment and a separate input grant.
  Colours can test the initial contract with one task per session.

## Consequences

Before enabling real vendor profiles, verify the engine-free consumer build,
direct argv launch, the structured-output channel, bounded evidence, and the
redaction seam with fixture processes. Then verify denial before spawn,
approval refusal before typing, and ambiguity without redispatch. Run the four
live Colours cases only after the selected fixture paths and vendor permission
profiles are available. Each checks exact file outcomes, ordering and evidence
association. The deterministic Colours regression remains runnable without
vendor accounts or processes.
