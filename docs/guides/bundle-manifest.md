# A bundle's manifest

`bundle.json` says what a workflow is, so a person or a model can choose it and
the engine can hold its runs to it. Its fields and what the engine checks are in
centurion-engine's
[command reference](https://github.com/locusipse/centurion-engine/blob/main/docs/cli.md).
This guide says what Centurion adds: the step kinds it records, rehearsals and
conversion.

The manifest is `"schema_version": 2`. A bundle of the earlier form is refused
when it is installed or started, with the fields it is missing and the command
that converts it. A run that was open before the update goes on, and still
starts its old child bundles.

A list that may be empty must be a list in Lua too: an output contract that
declares `"logs": "array"` refuses `{}`, which is what an empty table encodes
as. `wf.finish` sends `logs` as a list; build your own with `json.array`.

## Rehearse

```sh
centurion workflow rehearse ./bundles/flow
centurion workflow rehearse ./bundles/flow --with ./library
```

A rehearsal runs the bundle's Lua for each case of `rehearsal.json`, beside
`bundle.json`, on a database of its own. Every activity is answered without its
program: no model is called, no command runs and nothing outside the temporary
directory is written. It fails when a case takes a step, stops at a gate or
starts a child that the manifest does not list, or does not end as the case
says. A listed one that no case reaches is printed and does not fail.

A child run may name a bundle beside this one, or one under a `--with`
directory.

```json
{"schema_version": 1, "cases": [
  {"name": "approved", "input": {"task": "x"}},
  {"name": "rejected", "input": {"task": "x"}, "ends": "failed",
   "gates": {"start": "reject"}},
  {"name": "build fails", "input": {"task": "x"}, "ends": "failed",
   "answers": {"build": {"result": {"passed": false, "exit_status": 1}}}}
]}
```

- `holds`, beside `cases`, names the capabilities a parent would hold, such as
  `"holds": ["agent.run"]`. A bundle that only runs as a child declares no
  grant of its own, since it holds its parent's; this gives its rehearsal the
  same. It applies to the rehearsed bundle and to no install.
- `input` is the run's input; without it, the simplest value the input contract
  admits. `ends` is `completed` (the default) or `failed`.
- `answers` is by activity key, where `*` matches any characters.
  `{"result": {...}}` is laid over the default result, object by object, and
  `{"fail": {"code": "...", "message": "..."}}` fails the call. A list answers
  successive calls, and its last entry repeats.
- `gates` is by the gate's name: `approve` (the default), `reject` or `revise`;
  for a question, a choice or the text of the answer. A list works as above.

The default result of a command is exit status 0 with no output, of a model
call a completed one whose structured answer is the simplest its schema admits,
and of any other activity an empty object. A `wait` for a signal is not
scripted, so a case that reaches one does not finish.

## What the lists hold

A step's `id` is its activity or child-run key, or a gate's name; `*` in it
matches any characters, as in `phase-*.agent`. With
`repeats`, the `id` also matches every `id-<anything>`: the step `phase-0.agent`
covers `phase-0.agent-2` and `phase-0.agent-3`. The kinds Centurion writes are
`exec` (a program), `model` (a model turn), `gate`, `child` (child runs) and
`activity` (any other activity). A rehearsal
compares names, not kinds, and lists only what the run itself does, not what its
children do.

## Convert

```sh
centurion workflow convert ./bundles/flow
```

It rewrites a `bundle.json` of the earlier form in place:

- `grants` becomes `needs`, and `version` is raised by one, because an installed
  version cannot be given a new manifest. A bundle that names this one in its
  `children` or its Lua needs the new version.
- `steps`, `gates` and `children` are what the cases of `rehearsal.json` took.
  With no `rehearsal.json` one case runs with the default answers, so the steps
  of branches it does not reach are missing.
- `purpose`, `requires`, `effects` and `output_contract` hold `"TODO"`. A person
  or a model fills them in; no install takes a bundle that still says `TODO`.
  Each gate's `shows` is empty.
