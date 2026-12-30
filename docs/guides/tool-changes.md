# Changes of the tools, and the check of workflows

Centurion's tools grow, split and go: activities, capabilities, functions of the
`centurion.workflow` library, the library's child bundles, Lua surfaces and the
manifest form. Each release carries a list of those changes, and a check reads
your workflows against it. Neither calls a model, runs a workflow or opens a
database.

```sh
centurion workflow changes                  # the list this program was built with; --json
centurion workflow check ./bundles/flow     # a bundle, or a folder of bundles; several may be given
centurion workflow check --configured       # the folders config.toml lists
centurion --json workflow check ./bundles   # centurion.workflow-check.v1
centurion workflow check ./bundles --changes changes.json   # another list, such as a later release's
```

## What the check says of a workflow

| Answer | Meaning |
|---|---|
| `fine` | Nothing in the list asks anything of it |
| `must change` | It uses a tool that is gone or changed, or that goes in the version named. "no longer works" says it is that way in this program |
| `cannot tell` | A name, or the argument that decides what is called, is made while the workflow runs, or the library is passed around. The tools it may use are named. It is never reported as fine |
| `could use something new` | A tool added since improves on one it uses |

It exits 0 when nothing stops working in this program, also when a change is
announced or it cannot tell; 1 when a workflow no longer works or a folder
cannot be read; 2 for a wrong command line.

## What counts as a use

- An exact name in the manifest's `needs`, `children`, `engine_version` or
  `schema_version` (`manifest@2`). Other fields are not read.
- A string in a `.lua` file that is exactly a tool's name, such as
  `"centurion.check@1"`. A comment and a longer string are not uses. Evals
  (`*_eval.lua`) and what is under `testdata/` are not read.
- A call of a function of the library, `wf.agent(...)`: the list says which
  tools each function calls and which argument decides it. `wf.agent` calls
  `centurion.agent@3` only with `isolation`; `wf.run_child()` calls version 1
  and `wf.run_child(2)` version 2.

## What the check cannot see

- **Installed bundles.** It reads folders. A workflow installed with
  `bundle install` from a folder you do not give it is not read, and an installed
  workflow keeps the copy of the library it was installed with.
- **Changed behaviour.** A capability that behaves differently under the same
  name and schemas, or a grant's limit that is now read differently, is in the
  list only when someone wrote it there.
- **Whether the workflow still does its job.** `workflow rehearse` and
  `centurion eval` say that.
- **Text is all it reads.** It follows a tool's name and the library's table
  through a literal, not through your program. It says `cannot tell` for the
  cases it can recognise: a name built at run time, the library or
  `workflow.activity` held or passed as a value, options that are not a table
  written in the file. Code written to hide a name from it can still do so. For
  `wf.parallel` it reads what functions of no parameters return as options; a
  named function used as a thunk beside them is not read.

## For those who change a tool

The list is [`src/tools/changes.json`](../../src/tools/changes.json), built into
the program. Beside it, [`src/tools/released.json`](../../src/tools/released.json)
holds what the last release served. A test fails unless every difference between
this build and that release has an entry, and every entry shows in a difference
(an `announced` or `unseen` entry has none to show).

| The test sees | It does not see |
|---|---|
| A name or version that came or went; the schema digests of an activity and a capability; the Lua code of an activity, of `lua/workflow.lua` and of a library child bundle; the surfaces and manifest forms | C++ inside a capability that behaves differently under the same schemas, and what a grant's limits accept beyond their schema |

Such a change needs its entry too, with `"unseen": true`; only review catches a
missing one.

An entry:

```json
{"tool":"centurion.agent@1","kind":"activity","change":"removed","in":"0.7.0","announced_in":"0.6.0",
 "replaced_by":["centurion.agent@2"],"must_change":true,"what":"One sentence."}
```

- `kind`: `activity`, `capability`, `library`, `bundle`, `surface` or
  `manifest`. `change`: `added`, `changed`, `split`, `announced` or `removed`.
- **A tool that goes is announced one release before**: an `announced` entry in
  one release, then `removed` with `announced_in`. `released.json` records what
  the release announced, and the test refuses a removal after 0.5.0 that it did
  not.
- `must_change: false` for a change that asks nothing of a workflow, such as a
  Lua edit without effect.
- A `changed` entry for code carries `digest`, the new digest, which the failing
  test prints. Another byte changed later needs the digest again, so the entry
  is read again.
- `instead_of` on an `added` entry names what the new tool improves on; only
  then does the check say "could use something new".
- `unless_listed`: a manifest that lists one of these children has made the
  change already.
- `library` in the same file is the table of what each function calls. A test
  compares it with `lua/workflow.lua`, and another with the rehearsal of every
  shipped bundle.

After a release, write `released.json` again from the released commit, and keep
the older entries:

```sh
CENTURION_WRITE_RELEASED=$PWD/src/tools/released.json \
  build/debug/src/daemon/centurion_daemon_tests "the list of changes accounts for every difference from the last release"
```
