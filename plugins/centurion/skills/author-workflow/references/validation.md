# Bundle and runtime checks

## Use the target build

Read the target's [engine pin](https://github.com/locusipse/centurion/blob/main/docs/engine.md)
and use that engine revision's `docs/cli.md` for manifest fields and host
surfaces. Check `centurion version` and `centurion script check --help` on
the actual executable. Select the least host surface that supplies the
required calls. Check the target host's registered activities and their
versions, input and output types, grants, and retry semantics. Test fixture
activities belong to their test host.

A bundle starts with `bundle.json` and a Lua entry file. Use a new version
when any installed bundle input changes. Child bundle definitions must be
available to the target runtime. For child calls and runnable examples, see the [Lua authoring reference](lua.md).

## Check in a disposable database

Start with `centurion script check ENTRY --engine-version VERSION --input JSON`.
It checks the first decision against an empty history. For dependent branches
and joins, use supported fakes or an effect-free fixture and inspect the full
run history in a fresh local database. The command sequence is:

```text
centurion --database DB db migrate
centurion --database DB bundle install BUNDLE_DIRECTORY
centurion --database DB run start NAME@VERSION --input JSON --wait --timeout 10 --local
centurion --database DB run history RUN_ID
```

Use a new database path and unique bundle names for testing. Inspect the
terminal workflow result and the history. A successful bundle install or
first-decision check covers only that part of qualification.

## Hand off for submission

Preserve the authored Lua, manifest, spec snapshot, acceptance checks, and
check results. Ordinary bundle installation covers engine definitions. Its
current manifest schema has no generic submission attachment or budget fields.
Carry the artifact paths, scope and budget in the handoff to the submitter.

The [live admission requirements](https://github.com/locusipse/centurion/blob/main/docs/adr/0067-agent-written-loops-are-checked-and-pinned.md)
include sandbox validation, a fake dry run, a cost estimate, policy ceilings,
and a done check. Report unavailable gates as blockers for live submission.
`session.run` is reserved for Centurion's trusted session workflow.
Use the [Colours replay preflight](https://github.com/locusipse/centurion/blob/main/docs/spec.md#colours-replay-preflight)
when authoring the ordered or parallel Colours fixture.
Author bundle manifests without `session.run` grants and keep the root input,
spec and acceptance checks in the handoff. The operator can then use
[the reviewed Colours command](https://github.com/locusipse/centurion/blob/main/docs/spec.md#run-reviewed-colours-live)
with the approved package digest, cost estimate, budget and prepared guests.
A `process.exec` grant is the counterpart: a manifest may carry one, under
the rules in [the next section](#grant-process-exec-for-centurioncheck1), and
it never reaches Claude or Codex.

Use the same selected Codex profile for preflight and reviewed execution.
The host defaults to `codex-interactive`. Select `codex-exec` for headless
Workbench runs. The approved request is supplied by the host and the
workflow passes it through unchanged.

## Grant `process.exec` for `centurion.check@1`

A bundle whose workflow calls `centurion.check@1` (see the
[Lua reference](lua.md#run-a-build-or-test-with-centurioncheck1)) declares one
`process.exec` grant in `bundle.json`. The contract is
[ADR-0087](https://github.com/locusipse/centurion/blob/main/docs/adr/0087-check-activity-and-process-exec-contract.md)
(proposed), which completes ADR-0060. A bundle without the grant fails the
attempt with `capability_not_granted`.

```json
"grants": [
  {
    "capability": "process.exec",
    "limits": {
      "worktree": "/abs/wt",
      "programs": ["/usr/bin/make"],
      "env": {"allow": ["CC"], "pass": ["PATH", "HOME"], "secret": ["NPM_TOKEN"]},
      "max_deadline_ms": 600000,
      "max_output_bytes": 1048576
    }
  }
]
```

| Limit | Rule |
|---|---|
| `worktree` | Required. An absolute path to an existing directory, resolved on every call, never a filesystem root. A string only: an object form is reserved and refused. |
| `programs` | Required, 1 to 64 absolute paths to existing executables. |
| `env.allow` | Names the workflow's input may set. |
| `env.pass` | Names copied from Centurion's own environment when set. There are no default variables: list `PATH`, `HOME`, `TMPDIR` and the like when the build needs them. |
| `env.secret` | Optional. Names that are a subset of `pass` and disjoint from `allow`. Their values, at least 8 bytes each, are scrubbed from both streams as `[redacted:NAME]`. Input never sets a secret. |
| `max_deadline_ms` | Required, 1 to 86400000. |
| `max_output_bytes` | Required, 1 to 4194304, per stream, measured on the encoded text. |

`env` and each of its keys are optional. Unknown keys are refused.
The grant is checked when a root run starts and again on every call. A grant
is refused with `invalid_grant` (at start, the run fails with
`grant_refused`) when:

- a limit is missing, out of range, of the wrong type or unknown;
- the worktree is missing, is not a directory, is relative, is a filesystem
  root or is an object;
- a program is relative, does not exist or is not an executable file, or the
  list is empty, has more than 64 entries or lists a program twice;
- any path component of a program, or of its `realpath`, is `claude`, `codex`,
  `claude-code`, `@anthropic-ai` or `@openai` (case-insensitive), or either
  basename starts with `claude-` or `codex-`;
- a name in `allow`, `pass` or `secret` matches `ANTHROPIC_*`, `CLAUDE_*`,
  `OPENAI_*` or `CODEX_*`;
- a name is not an environment variable name or is listed twice in one list;
- `allow` and `pass` overlap, `secret` is not a subset of `pass`, or `secret`
  overlaps `allow`;
- a secret's value in Centurion's environment is shorter than 8 bytes (this
  one fails the call, not the start).

A call is refused with `program_not_granted` when `argv[0]` is not an exact
entry or the basename of exactly one entry (a bare name that matches several
entries is refused too), `cwd_outside_worktree` when `cwd` is absolute or
leaves the worktree by `..` or a symlink, `env_not_granted` for an input
variable outside `allow`, and `deadline_over_ceiling` when `deadline_ms`
exceeds `max_deadline_ms`.

Rules for the author and the reviewer:

- **A granted command is trusted with the host.** It runs with Centurion's
  user, toolchains, network and file system. `process.exec` is not a
  sandbox, and the worktree is the command's starting directory, not a
  boundary it cannot leave. Grant the narrowest program list the checks need.
  A granted interpreter such as `sh`, `node` or `python` can run anything.
- **Every listed program is declared safe to repeat.** `centurion.check@1`
  passes `again = true`, so a bundle that grants `process.exec` and calls it
  states that each listed program may run twice (a retry, or a cancelled
  check). Do not list a program that must never repeat, such as a deploy.
- **Never grant claude, codex or a credential variable.** Agents run through
  `session.run`, which a manifest does not grant (see above). The vendor
  rule is best effort: a renamed copy or a granted interpreter can still
  start one, so a reviewer rejects such a grant. Do not name `ANTHROPIC_*`,
  `CLAUDE_*`, `OPENAI_*` or `CODEX_*` variables, and do not put a secret in
  the input: the engine records input verbatim.
- **Grants are reviewed before admission.** Put the full `process.exec` block
  in the handoff, with the reason for each program, environment name and
  ceiling. The operator reviews it before the run is admitted.
- **The worktree is fixed in the bundle.** A grant names one directory. The
  example uses a placeholder path that the operator replaces; do not invent
  a path, and report that a per-run worktree is not yet supported.
- **A process that calls `setsid` or double-forks escapes** the supervisor's
  process group and can outlive the call. Treat that as a limit of the
  runtime, not something a workflow can fix.

Check a candidate with the [check example](../examples/check/bundle.json): it
grants `/bin/sh` with a placeholder worktree and runs a build script and then
a test script. Copy it, set a real worktree, and run it as
[the Lua reference](lua.md#run-the-examples) shows. A run that completes with
`passed: true` shows the grant is admitted and the activity ran; a script
that exits nonzero ends the run with the workflow's own failure.
