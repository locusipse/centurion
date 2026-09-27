# 0071 — The supervisor redacts stdout before it keeps it, and the transcript digest covers the redacted bytes

- Status: accepted
- Date: 2026-09-26
- Author: Claude Code agent, Centurion task 6591 (plan 1045 M2)
- Accepted-by: Operator, Centurion task 6591
- Accepted-on: 2026-09-26
- Ratification: independent
- Ratification-evidence: decision:1152

## Context

ADR-0064 binds a staged transcript to its SHA-256 digest: the file is the
evidence of what a command wrote. Provider agents are handed a credential,
and recorded captures show vendors echoing it: `codex exec` prints a
first-8/last-4 masked fragment of a rejected key, and nothing stops a
vendor, or an agent's own tool call, from printing the whole value.

Task 6599 scrubs every string the provider module returns, but a transcript
is written by the supervisor as bytes arrive. Staging raw stdout would put
the credential on disk. Scrubbing the file afterwards would change the
bytes the digest describes. Keeping a raw private copy next to a scrubbed
published one would still leave the credential at rest.

## Decision

`exec::launch_observer` gains `redact_output(chunk, final)`. The supervisor
calls it with each stdout chunk after `on_output` has seen the chunk raw.
It retains and streams to the transcript exactly the bytes the hook returns,
and calls it once more at end of stream (`final`, empty chunk) to release
anything held back.

The retained `standard_output_`, the staged file, its byte count and its
digest therefore all describe the same redacted bytes. The digest attests
"what the command wrote, as redacted by the caller", and that is the
documented meaning. Refusal detection and classification are unchanged,
because `on_output` still sees the raw stream.

The provider supplies `output_redactor`. A credential can straddle two
reads, so the redactor holds back only a tail that could still become a
match: a proper prefix of the value, or the masked form's first 8
characters and `*` run whose last 4 have not arrived. Fed any split of a
stream, its output equals redacting the whole stream. Tests check every
two-way split, a three-way grid, and byte-by-byte delivery.

Each provider attempt's transcript is staged under the daemon-owned,
owner-only `provider-transcripts/` directory, as `<attempt id>.jsonl`. The
result's `transcript_artifact` names the staged key, byte count, digest,
encoding and truncation. The ledger's `transcript_artifact_id` stays null.
It is a foreign key to a *published* artifact, and publication belongs to
the inspection milestone.

## Consequences

- A transcript can never be the place a credential leaks, and no raw copy
  exists anywhere.
- The digest no longer proves byte-for-byte what the child wrote when a
  hook is set. It proves what was kept after redaction, which is the only
  thing it is safe to keep.
- Commands without a hook, and `command.exec` today, keep the exact bytes,
  as before.
- A pathological unterminated `*` run is held back to at most 64 KiB, then
  released.

## Alternatives considered

- **Scrub the staged file after the run.** This changes the bytes the
  digest describes, and the raw credential sits on disk for the whole run.
  Rejected.
- **Stage a raw copy privately and publish a scrubbed one.** The credential
  would still be at rest, now in two places. Rejected by the operator.
- **No provider transcripts.** Evidence of what an agent said is exactly
  what an operator reaches for after a surprising run. Deferred rather than
  refused.
