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

## A step of the bundle's own

A bundle may bring the Lua of a step: `activities` names the file, and the
workflow calls it by its plain name (the engine's command reference says how;
it needs `lua-5.5-v15`). Centurion runs it wherever it runs the bundle. It may
call what its run was granted. For now it may not call `agent.run`,
`turn.call` or `git.publish`, which fail with `not_in_bundle_step`: a loop of
model calls or a publication inside one step would show as one step of the run.
Once its attempt is stopped, such a step starts no further capability call: the
call fails with `attempt_stopped`, also a clean-up call.
Its file is part of the bundle's digest, so a change asks for approval again.
`centurion script check` of such a file only parses it, and warns when the file
names one of the three.

## A list the start gives

`{"from_input": "programs"}`, where the input contract declares `programs` an
array, stands for the whole `programs` of a `process.exec` grant. Each program
it names is approved as a written one is. A grant can't mix fixed entries with
such a list, and a manifest grants a capability once: a workflow that always
runs one program beside a project's own takes the whole list from its caller.

A start fills only what the approval question shows: a blank stands only for a
program or a folder that the question names. These are `worktree`,
`worktree.repository` and `programs` of `process.exec`; `repository`,
`read_dirs` and the first word of a command of `agent.run`; `repository` of the
`workspace.*` capabilities and of `store.document`; and `repository`, `git` and
`gh` of `git.publish`. A blank anywhere else is refused, by an install and, for
a bundle installed before this was checked, by a start: the message names the
place.

An approval holds for a program's file, or a folder with all below it, wherever
the workflow names it, and the question does not say which place uses it how. So
two more blanks are refused, in the same places:

- A blank for a program where another place names a program, written or blank:
  an entry of `programs`, the first word of another command, `git` or `gh`. The
  entries of one `programs` list are one use, and the whole list from one input
  stays allowed. `git.publish` always names both `git` and `gh`, so neither
  takes a blank.
- A blank for a folder that is written in (`worktree`, the `repository` of
  `agent.run`, `workspace.take` and `git.publish`) where another input or
  written folder is named for another use. One input may fill several places. A
  blank that only reads is taken.

Fix the value in the manifest or make two workflows. Written folders and
programs are part of the approved bundle and cannot be swapped by a start.

Two limits: an eval cannot run a bundle that has a blank (each case ends in an
error), and see the rehearsal below for calls that it fails although a run would
complete.

## Rehearse

```sh
centurion workflow rehearse ./bundles/flow
centurion workflow rehearse ./bundles/flow --with ./library
```

A rehearsal runs the bundle's Lua for each case of `rehearsal.json`, beside
`bundle.json`, on a database of its own. Every activity is answered without its
program: no model is called, no command runs and nothing outside the temporary
directory is written. It fails when a case takes a step, stops at a gate or
starts a child that the manifest does not list, takes one as another kind, or
does not end as the case says. It also fails a case that leaves a scripted
answer or gate answer unused, naming its key and the case: a mistyped key would
otherwise walk another path. A listed one that no case reaches is printed and
does not fail. It also fails on anything an install would refuse, such as a
field that still says `TODO`.

A case that would not end is stopped and reported as
`case X did not end after ...`: after 200 runs, 4000 events of history, 500
returns for answers and timers, or 30 seconds. Interrupting the command removes
its temporary database.

A step of the bundle's own that calls no capability runs for real, so its rule
is tried. One whose code, or a module it names, mentions `capability` is
answered like any activity, and so is any step the case gives an answer for.
A step whose own file calls `capability.call("agent.run", ...)`, `turn.call`
or `git.publish` written so, fails as it would in a run, unless the case answers
the step. Anything less plain, such as one of the three names in a string or in
a required module, only warns. A step's kind is `activity`. It also fails a
direct call that a run would never make or would survive: inside `pcall` with a
function, in a branch that is not reached, or on a local table named
`capability`. A scripted answer for the step gets past it.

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
  same. It applies to the rehearsed bundle and to no install, and each rehearsal
  prints what it adds: a start of the bundle on its own is refused it.
- `input` is the run's input; without it, the simplest value the input contract
  admits. `ends` is `completed` (the default) or `failed`. A failed case may
  give `code`, the error code its end must have.
- `answers` is by activity key, where `*` matches any characters.
  `{"result": {...}}` is laid over the default result, object by object, and
  `{"fail": {"code": "...", "message": "..."}}` fails the call. A list answers
  successive calls, and its last entry repeats. Every entry has to be used.
- `gates` is by the gate's name: `approve` (the default), `reject` or `revise`;
  for a question, a choice or the text of the answer. A list works as above.

The default result of a command is exit status 0 with no output, of a model
call a completed one whose structured answer is the simplest its schema admits,
and of any other activity an empty object. A `wait` for a signal is not
scripted, so a case that reaches one does not finish.

## What the lists hold

A step's `id` is its activity or child-run key, or a gate's name; `*` in it
matches any characters, as in `phase-*.agent`. With `repeats`, the `id` also
matches every `id-<anything>`: the step `phase-0.agent` covers
`phase-0.agent-2`, and a turn covers the keys of its tool calls below it.

The kinds are `exec` (a program), `model` (a model turn), `gate`, `child`
(child runs) and `activity` (any other activity). A rehearsal compares each
step's kind, the bundle of a `child` step that names one, and each gate's kind,
`approval` or `question`. A step that may start more than one bundle names
none. What a gate `shows` cannot be observed and is not checked. Only what the
run itself does is compared, not what its children do.

## Move a bundle of the earlier form

A bundle of `"schema_version": 1` is refused when it is installed or started,
with the fields it is missing and the command that converts it. A start is also
refused when a child the workflow lists, in its folder, cannot be installed. A
run that was open before the update goes on, and still starts its old child
bundles. Convert the bundle, then check its Lua:

- A contract has only `schema_version`, `additional_properties` and `required`,
  and an output contract also `states`. Remove any other key, such as
  `optional`: an earlier release accepted it and never read it. A field that may
  be absent is admitted unchecked only where `additional_properties` is true.
- A workflow must return an object. Where it returns a list, a string or a
  number, write `workflow.complete(json.encode({ result = value }))`.
- A list that may be empty must be a list in Lua too: an output contract that
  declares `"logs": "array"` refuses `{}`, which is what an empty table encodes
  as. `wf.finish` sends `logs` as a list; build your own with `json.array`.

## Convert

```sh
centurion workflow convert ./bundles/flow
```

It rewrites a `bundle.json` of the earlier form in place:

- `grants` becomes `needs`, and `version` is raised by one, because an installed
  version cannot be given a new manifest. A bundle that names this one in its
  `children` or its Lua needs the new version. A file with both `needs` and
  `grants` is refused.
- A field of the new form that the file already has is kept as written.
  `steps`, `gates` and `children` gain what the cases of `rehearsal.json` took
  and they do not cover. With no `rehearsal.json` one case runs with the default
  answers, so the steps of branches it does not reach are missing.
- The number of a phase is written `*`, as in `phase-*.agent`. Where steps that
  differ come to one id, it says so.
- An absent `purpose`, `requires`, `effects` or `output_contract` is written as
  `"TODO"`, for a person or a model to fill in. A folder install, a start by
  name, `bundle install` and `rehearse` refuse a field that still says `TODO`.
  An added gate's `shows` is empty.
