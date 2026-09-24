# 0063 — Command telemetry is redacted where it is built

- Status: accepted
- Date: 2026-09-24
- Author: Claude Code agent, Centurion task 5808
- Accepted-by: Claude Code agent, Centurion task 5808
- Accepted-on: 2026-09-24
- Ratification: self

## Context

A supervised command is handed secrets as a matter of course: a token in an
argument, a credential in its environment, an API key it then prints while
failing. Telemetry about that command leaves the trust boundary — a log line
reaches a file, a shipper, a dashboard, and eventually people and systems that
were never party to the command — and audit evidence is durable and read later
by whoever is reconstructing an incident.

Both are the wrong place for a credential, and both are where one ends up if
nobody decides otherwise.

## Decision

### Redaction happens where the record is built, not in a sink

A logging sink can be reconfigured, replaced, bypassed by a second sink, or
simply not applied on the path somebody adds next year. A record that never
contained the secret cannot leak it through any of those. So
`telemetry_for` constructs a record that structurally cannot carry the
sensitive parts, and everything downstream is free to treat it as safe.

### Three things are never emitted

- **The argument tail.** A token, a password or a signed URL is most often an
  argument. The record keeps the argument COUNT and the digest the ledger
  already stores — enough to tell two invocations apart and to match one to its
  ledger row — and never the values.

  Including the "obviously harmless" leading arguments was rejected. Filtering
  a tail by judgement is what fails on the argument nobody anticipated;
  dropping it by rule cannot.

- **The output.** Captured stdout and stderr are whatever the command chose to
  print, which routinely includes the secret it was given. Byte counts,
  truncation flags and encoding fidelity are reported; content is not. A
  transcript that genuinely needs reading is staged as an artifact under access
  control (task 6588), not inlined into a log line.

- **Absolute host paths.** `/Users/someone/...` or `/home/deploy/...` discloses
  the account the daemon runs as and the layout of the host. Paths are reduced
  to their final component, and free text that may embed one — a spawn failure
  names the executable it could not start, which is absolute by construction —
  is swept by `redact_host_paths`.

### Reduction, not deletion

`/usr/bin/env` becomes `env`; it does not vanish. A record that said nothing
would be trivially safe and useless, and a diagnostic with the path deleted
says something different from what actually happened. The same reasoning keeps
a bare `/` intact and leaves a RELATIVE path alone: `bin/tool` discloses
nothing about the host, and only a `/` that starts a token begins an absolute
path — treating every `/` as one turned `bin/tool` into `bintool` before that
distinction existed.

### The rendered record is canonical

Keys are emitted in a fixed ascending order so the same command produces the
same bytes. Audit evidence is compared and digested, and a record whose byte
representation depended on map iteration order could not be either.

## Consequences

- Telemetry and audit evidence can be logged and retained without a separate
  scrubbing step, and without the operational reflex of "do not log that one".
- What is lost is the ability to see a command's output in telemetry. That is
  the point; the transcript path exists for when it is genuinely needed.
- The absence is enforced by tests that plant a distinctive secret in every
  place a command can carry one and search the WHOLE rendered record for it,
  rather than checking named fields. A case that checked only the fields its
  author thought of would pass while the leak sat in the one they forgot.
