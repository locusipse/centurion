# 0067 — Provider configuration names credentials by reference, and enters the fingerprint by name

- Status: accepted
- Date: 2026-09-25
- Author: Claude Code agent, Centurion plan 1045 task 6592
- Accepted-by: Claude Code agent, Centurion plan 1045 task 6592
- Accepted-on: 2026-09-25
- Ratification: self

## Context

Provider activities (plan 1045) launch vendor agent CLIs: `claude`, `codex`,
and a test fixture. A host needs to know, per vendor, which executable to run,
where its credential comes from, which state directory and `PATH` the child
gets, and which CLI versions it accepts (tech spec D5, D10, D12, D15).

Two things make this more than a list of settings. A credential is a secret,
and the daemon's configuration feeds surfaces that are not secret: startup
diagnostics, and the effective-configuration fingerprint a joining host is
checked against. And the daemon's own configuration schema holds only flat
scalar keys, so a nested `providers.<vendor>` object cannot live in it.

## Decision

### A document path, as `command_policy` is

The daemon's configuration gains one scalar key, `providers`, naming an
absolute path to a closed JSON document (`schema_version` 1, a `providers`
object keyed by vendor). Empty configures nothing, and the daemon behaves
exactly as before. A configured document is loaded and validated at the
invocation edge alongside every other configuration refusal, so a malformed
one exits 2 in every mode, `--migrate-only` included. Unknown or duplicate
keys, unknown vendors, relative paths, `PATH` entries containing `:`,
inverted or non-numeric version ranges, and durations outside the
runtime-policy grammar are each refused by name.

### Credentials are references; the configuration never holds a value

`credential` is `none` (the vendor authenticates from its state directory),
`env:NAME`, or `file:PATH`. Loading records the name or path and never reads
the secret. An `env:` name must be non-empty with no `=` or NUL. A `file:`
must be an owner-owned, uniquely linked regular file with no group or other
permission bits; it is inspected at load and read only at launch. A
credential string that matches none of the three forms is refused by naming
its prefix only, so a secret pasted there by mistake is not echoed.

What loading does NOT check is whether the command exists or its version is
in range. An absent or out-of-range CLI is a readiness state (`unavailable`,
D3/D15), not a configuration error.

### The fingerprint composes; runtime policy's closed set is not widened

Runtime policy fingerprints a closed set of eleven lifecycle and budget keys.
Rather than add providers to that set, the daemon composes: with no
providers, the published fingerprint is exactly runtime policy's, so every
existing host keeps its identity. With providers, it is SHA-256 over runtime
policy's fingerprint and a provider digest. The digest renders every field,
length-prefixed so a value containing a newline cannot impersonate another
field. For a credential it renders the source and the variable name or file
path. Renaming the variable therefore moves the fingerprint, and a different
secret value cannot, because no value is ever present to render.

## Consequences

- Two hosts that may launch different vendors, or read a credential from
  different variables, no longer look interchangeable.
- A rotated secret does not change a host's identity; renaming where it
  lives does.
- The validated configuration reaches the engine as
  `runtime_configuration::providers_`. The descriptor family (task 6591),
  vendor state attachment (6593) and credential injection (6599) consume
  it; none does yet.
