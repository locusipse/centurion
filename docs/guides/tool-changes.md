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
| `fine` | Everything the workflow runs was read, in the forms below, and nothing in the list asks anything of it |
| `must change` | It uses a tool that is gone or changed, or that goes in the version named. "no longer works" says it is that way in this program |
| `cannot tell` | Its code does something in a form the check does not follow. The tools that may be behind it are named, when there are any. It is never reported as fine |
| `could use something new` | A tool added since improves on one it uses |
| under `unread` | The bundle cannot be read: a file that is missing, too large or not Lua, or a manifest of a form this program does not know |

**Exit status 0 does not mean that every workflow is fine.** It exits 0 when
nothing is known to stop working in this program: also when a change is
announced, and when it says `cannot tell`. It exits 1 when a workflow no longer
works or a bundle cannot be read, and 2 for a wrong command line. A program that
updates Centurion or a workflow reads the JSON, `workflows[].verdict` and
`unread`, and treats `cannot_tell` as not checked.

A workflow that starts a child workflow of yours is checked by itself: name the
child's folder too. The parent of a workflow that stops can be `fine`.

## What is read

The manifest, the entry it names (whatever its name), and the modules that the
entry requires, one through another, also those named `*_eval.lua` or kept
under `testdata/`. Every `.lua` file is read when a module may be required that
the text does not name. The library is not read from the folder.

- The manifest has `schema_version` 1 or 2, an `engine_version` this program
  serves, an `entry` in the folder, `needs` (or `grants`) as a list of objects
  with a `capability`, `children` as a list of names, and no key twice.
  Anything else is `unread`.
- A bundle with `activities`, its own steps, is `cannot tell`: their files are
  not read yet.
- A file holds at most 1 MiB and the Lua of a bundle 8 MiB, a folder at most
  10,000 entries. Expressions and blocks nest at most 200 levels, so a table in
  a table 199 deep is read; a function inside an expression counts as two. A
  `.lua` file that leads out of the folder, as a link, is refused, as
  `bundle install` refuses it. A line ends where Lua ends it, also at a carriage
  return.

## The forms the check follows

A name in the manifest's `needs`, `children`, `engine_version` or
`schema_version`, and a string in the code that is exactly a tool's name, such as
`"centurion.check@1"`, are uses. A comment and a longer string are not.

Beyond that, the check follows these forms and no others. "A name" below is a
string, a constant of the library (`wf.AGENT_ACTIVITY`), or a local that is
declared with one of them and never assigned. "A table" is a constructor in
place, or a local declared with one and never assigned, whose name otherwise
stands only as `t.key = value`, `t[i] = value`, `table.insert(t, value)`, `#t`,
`for _, v in ipairs(t)` where `v` is only asked for its fields (`v.key`), or one
of the arguments below.

| Form | What is followed |
|---|---|
| `local wf = require("centurion.workflow")` | The only way to hold the library |
| `require("module.of.the.folder")` | With the name written as a string |
| `wf.CONSTANT` | Read, wherever the value goes |
| `wf.tools.name` | In the list of a tool loop, or a local that stands only there |
| `wf.name(...)` | A direct call of a function |
| `wf.agent(prompt, options)` | `options` is a table, or absent or `nil`; `isolation` is absent, `nil`, or a string written in the constructor. The prompt may be anything, but a call in last place may also give the options: `wf.agent(build())` is `cannot tell`, `wf.agent((build()))` and `table.concat`, `string.format`, `json.encode` and `tostring` are followed |
| `local function f(p, o) ... wf.agent(p, o) ... end` | `o` stands nowhere else in `f`, which has at most nine parameters and is only called: what each call gives is read. The translator's `js_agent` is this |
| `wf.parallel(list, ...)` | `list` is a table of functions written there, or locals of functions that stand only in such tables; each returns nothing, or a value and then options as for `wf.agent` |
| `wf.run_child(n, ...)` | `n` is absent, `nil` or a number |
| `wf.tool(definition)` | `definition` is a table whose `activity`, if any, is a name |
| `wf.tool_loop(request, ...)` | `request` is a table; its `tools` is a table of `wf.tools.name`, `wf.tool(...)`, definitions as above, or locals of them |
| `workflow.activity(x, name)`, `try_activity`, `child`, `start` | A direct call, with a name |
| `workflow.children(x, spec)` | `spec` is a table whose `workflow` is a name, and `items` a table of tables whose `workflow`, if any, is a name |
| `workflow.anything_else` | Any other member of `workflow` |
| `capability.call("name", ...)` | With the name written as a string |

**Everything else is `cannot tell`**: the library, `require` or `workflow` held,
passed, indexed with `[...]`, called as a method or assigned to; `table`,
`string` or `json` used other than as `name.member`, `tostring` or `ipairs` given
another value; `_G`, `_ENV`, `load`, `dofile`, `package` and `debug`; a key or a name made at run time; a
followed table that is also used in another way; `table.unpack` or `...` where an
argument that decides the call would be.

`wf.parallel` starts one child for all its thunks: `centurion-agent-call@6` when
any sets `isolation`, else `@5`. The check asks for that one; for both only when
it cannot be known before the run, such as a thunk that sets it on one path.
A translated workflow's `parallel` hands its thunks to the library through a
helper and is `cannot tell`. `wf.agent` calls `centurion.agent@3` only with
`isolation`; `wf.run_child()` calls version 1 and `wf.run_child(2)` version 2.

## What the check cannot see

- **Installed bundles.** It reads folders. A workflow installed with
  `bundle install` from a folder you do not give it is not read, and an installed
  workflow keeps the copy of the library it was installed with.
- **Changed behaviour.** A capability that behaves differently under the same
  name and schemas, or a grant's limit that is now read differently, is in the
  list only when someone wrote it there.
- **Whether the workflow still does its job.** `workflow rehearse` and
  `centurion eval` say that.

## For those who change a tool

The list is [`src/tools/changes.json`](../../src/tools/changes.json), built into
the program. Beside it, [`src/tools/released.json`](../../src/tools/released.json)
holds what the last release served. A test fails unless every difference between
this build and that release has an entry, and every entry shows in a difference
(an `announced` or `unseen` entry has none to show).

| The test sees | It does not see |
|---|---|
| A name or version that came or went; the schema digests of an activity and a capability; the Lua code of an activity, of `lua/workflow.lua` and of a library child bundle, with its manifest; the surfaces and manifest forms | C++ inside a capability that behaves differently under the same schemas, and what a grant's limits accept beyond their schema |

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
- `unless_listed`: the child bundles the change needs in `children`. It is asked
  only of a workflow that starts one of them and does not list it.
- `library` in the same file is the table of what each function calls. A test
  compares it with `lua/workflow.lua`, and another with the rehearsal of every
  shipped bundle.

After a release, write `released.json` again from the released commit, and keep
the older entries:

```sh
CENTURION_WRITE_RELEASED=$PWD/src/tools/released.json \
  build/debug/src/daemon/centurion_daemon_tests "the list of changes accounts for every difference from the last release"
```
