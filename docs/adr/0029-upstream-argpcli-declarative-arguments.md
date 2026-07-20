# 0029 — Declarative argument policy contributed upstream

- Status: accepted
- Date: 2026-07-20
- Supersedes: [ADR-0028](0028-adopt-etc-foundation-modules.md) point 5's
  post-parse-glue decision and its corresponding consequence.

## Context

[ADR-0028](0028-adopt-etc-foundation-modules.md) adopted `etc.argpcli` in
place of `centurion.argparse` and removed vendored CLI11. At the time,
`etc.argpcli` v0.1.0 had no equivalent for four behaviors the retired CLI11
facade provided and centurion's grammars depend on: environment-variable
fallback (`CENTURION_CLIPROXYAPI_URL`, `CENTURION_CLIPROXYAPI_API_KEY`,
`CENTURION_TRUSTED_HTTP_HOSTNAMES`), comma-splitting of a repeated option's
value, positivity checks, and narrow-integer range enforcement (the uint16
listener port). ADR-0028 accepted these as "a thin post-parse layer owned by
the consumers" — roughly 50–100 lines duplicated across the CLI and daemon
grammars.

Two further facts emerged while implementing that phase:

- The glue is not centurion-specific. Env fallback, list splitting, and range
  bounds are generic argument-parsing concerns; every future `etc.argpcli`
  consumer would reimplement them, and a post-parse layer cannot participate
  in the parser's own required-option enforcement or its structured error
  reporting.
- `etc.argpcli` v0.1.0 also assigned every token after the first positional to
  positional slots, so `run show <run-id> --config-dir X` failed with
  "unexpected argument". Centurion's CLI has a test-pinned byte contract that
  permits options after positionals (CLI11 permuted them), and no downstream
  token reordering can fix this correctly — the grammar must know which
  trailing tokens are option values.

## Decision

Contribute the missing behavior **upstream to `etc.argpcli`** as declaration
data rather than implementing it locally, and consume it through version
bumps of the vendored archive:

1. **`etc` v0.1.1** adds `option_node::environment_name_` (with an injectable
   `environment_lookup` seam and a `process_environment` default),
   `option_node::value_delimiter_`, and `minimum_`/`maximum_`
   `integer_bound`s on options and positionals. Precedence is
   flag > environment > declared default, enforced inside the parser before
   required-option checking; a help request suppresses the fallback. The same
   release adds `etc.json`'s `writer::value(json::value)` and `minify`,
   retiring centurion's file-local subtree re-emission walk.
2. **`etc` v0.1.2** makes the token walk permute options and positionals
   GNU-style: a `-`-leading token continues to parse as an option of the
   selected command after positional assignment has begun, while everything
   after a `--` terminator stays verbatim passthrough.
3. Centurion's grammars therefore declare these policies as data
   (`.environment_name_`, `.value_delimiter_ = ','`, `.minimum_ = 1`,
   `.maximum_ = 65535`) and own **no** post-parse validation layer. The only
   consumer-side rendering is a small formatter mapping a structured
   `option_action_error` onto the declaring option's name, since upstream
   renders parser-walk failures but not typed-conversion failures.

## Alternatives considered

- **Implement the glue locally, as ADR-0028 accepted.** Rejected: duplicates
  generic parsing concerns in two grammars, cannot integrate with the parser's
  required-option enforcement or structured errors, and leaves the next
  consumer to repeat it. The positional-permutation gap is not solvable
  downstream at all.
- **Reorder tokens before parsing to work around permutation.** Rejected: a
  downstream reorder cannot distinguish an option's value from a positional
  without reading the declaration, which is precisely the parser's job.
- **Keep CLI11 for the CLI and use argpcli only for the daemon.** Rejected:
  retains the dependency ADR-0028 removed and splits one grammar convention
  across two commands.
- **Relax the CLI's byte contract to require options before positionals.**
  Rejected: `run show <id> --config-dir X` is the documented and test-pinned
  spelling; changing it to accommodate a library gap inverts the dependency.

## Consequences

- Argument policy is declaration data, validated at compile time with the rest
  of the tree; a malformed policy (delimiter on a non-append option, range on
  a non-integer kind) is a build failure upstream, not a runtime surprise.
- Centurion carries no post-parse argument-validation code and no local JSON
  subtree re-emitter; the corresponding ADR-0028 consequence no longer holds.
- The upstream tests own the mechanism; centurion's process-level tests pin
  only its own wiring (that `--listen-port` really declares the uint16
  ceiling, that `--max-activities` really declares a positive minimum).
- This establishes the working pattern for the `etc` dependency: a gap found
  downstream is closed upstream and consumed through a pinned version bump,
  rather than accreting local compensation. The cost is a coordinated release
  — vendoring an upgrade still requires an authorized `GITHUB_TOKEN`.
- Diagnostics for an invalid daemon invocation are rendered through the
  logging facade, whose default sink is stdout; the exit-code contract (2) is
  unchanged. This predates ADR-0028 and is left as-is.
