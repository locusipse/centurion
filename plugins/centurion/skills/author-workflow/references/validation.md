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

Use the same selected Codex profile for preflight and reviewed execution.
The host defaults to `codex-interactive`. Select `codex-exec` for headless
Workbench runs. The approved request is supplied by the host and the
workflow passes it through unchanged.
