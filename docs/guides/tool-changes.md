# Changes of the tools, and the check of workflows

Centurion's tools grow, split and go: activities, capabilities, functions of the
`centurion.workflow` library, the library's child bundles, Lua surfaces and the
manifest form. Each release carries a list of those changes, and a check reads
your workflows against it. Neither calls a model or runs a workflow, and only
`check --installed` looks at a database, without changing it.

```sh
centurion workflow changes                  # the list this program was built with; --json
centurion workflow check ./bundles/flow     # a bundle, or a folder of bundles; several may be given
centurion workflow check --configured       # the folders config.toml lists
centurion workflow check --installed        # the bundles the database holds; with or without folders
centurion --json workflow check ./bundles   # centurion.workflow-check.v1
centurion workflow check ./bundles --changes changes.json   # another list, such as a later release's
```

## What the check says of a workflow

| Answer | Meaning |
|---|---|
| `fine` | Everything the workflow runs was read, in the forms below, nothing in the list asks anything of it, and [an install and a start](#what-an-install-or-a-start-would-refuse) would take it |
| `must change` | It uses a tool that is gone or changed, or that goes in the version named, or an install or a start would refuse it. "no longer works" says it is that way in this program |
| `cannot tell` | Its code does something in a form the check does not follow, or what an install or a start would say cannot be known. The tools that may be behind it are named, when there are any. It is never reported as fine |
| `could use something new` | A tool added since improves on one it uses |
| under `unread` | The bundle cannot be read: a file that is missing, too large or not Lua, or a manifest of a form this program does not know |

**Exit status 0 does not mean that every workflow is fine.** It exits 0 when
nothing is known to stop working in this program: also when a change is
announced, and when it says `cannot tell`. It exits 1 when a workflow no longer
works, a bundle cannot be read or the database asked for could not be checked,
and 2 for a wrong command line. A program that updates Centurion or a workflow
reads the JSON, not the exit status alone.

A workflow that starts a child workflow of yours is checked by itself: name the
child's folder too. The parent of a workflow that stops can be `fine`.

## Installed bundles

`--installed` reads the database that any other command would use: `--database`,
else the one configured. It takes the bundles that admit a run, and a retired one
while a run of it has not ended, each with the Lua and the manifest it was
installed with.

The database is not written and not migrated. SQLite's backup reads it, through a
connection that may only read, into a folder of the command's own in the
temporary directory; only that copy is opened and brought to this program's
schema. So it works beside a daemon, and with the database of an earlier release.
A database at rest, with no `-wal` or `-journal` file beside it, is read without
making any file there, also in a folder that may only be read. Beside a `-wal`
that a killed program left, SQLite may make or change the `-shm` index of it.

The copy holds everything the database holds. It is removed at the end and on
Ctrl-C or a termination signal. One left by a process that was killed outright is
removed by the next check with the same temporary directory. Every check makes
such a folder, also one of folders alone, for the database of its own that it
asks installs and starts of.

A release before 0.5.0 stored no manifest. Such a bundle is read with a manifest
of the earlier form made from what was stored, so it answers `manifest@1`, which
stops it, and what its Lua uses; runs of it that wait go on with that Lua. What
was not stored cannot be told: the entry is called `main.lua` in the findings,
and `stored_manifest` is false. That form lists no children, and its `digest`
is empty.

Each installed bundle carries the copy of `centurion.workflow` it was installed
with, and is judged by it: `wf.parallel` of an older copy starts that copy's child
bundles, and a removed one is `must change` with that child's name. What changed
in this program's library is not said of it. Where the check cannot follow what a
function of the copy calls, or what a constant of a copy it cannot read holds, it
says `cannot tell`, and why. A copy is followed by the tools its functions name:
a change only to which argument chooses among them is not seen. A child that the
copy's `wf.parallel` starts has to be listed, as for this program's. A folder with
a file `centurion/workflow.lua` is `must change`: an install refuses it.

A daemon that stops during a check may leave its `-wal` and `-shm` files, which
the check was still reading; the next command that opens the database removes
them.

## What an install or a start would refuse

For each folder the check also runs what `bundle install` runs, over a database of
its own that it removes, and for each folder and installed bundle what a start
checks: the grants against what each capability takes, the folders and programs
they name, and, of an installed bundle, the children it lists, theirs, and on. A refusal is a
finding `must_change` with `stops`, its `tool` `bundle install` or `run start`,
and its `what` the refusal as those commands give it. A blank of a grant is judged
with a stand-in in its place. A child that the Lua names with its version and the
manifest does not list is `must_change` too: the engine refuses to start it.

`fine` means that this program would install and start the workflow, as far as
that can be known without running it. It is `cannot_tell`, without `stops`,
where:

- a folder or program that a grant names is not there now, or not as a start needs
  it (no git work tree, a link, not executable): put it back, or name another;
  nothing else in the workflow has to change;
- a grant with a blank is refused with the check's own value in the blank, for a
  reason that may be that value's: the grant is not judged, and `what` names the
  keys whose blanks a start decides;
- an installed bundle lists a child that is not installed and needs no folder or
  program: it starts, and the run fails where it starts the child;
- the check itself fails, and `what` says why.

That no person has approved a folder or program yet is no refusal. Not asked:

- whether the host has the pools a bundle names;
- what a start's input puts in a blank;
- who starts it: the check asks as `local`, and a bundle may admit others only;
- whether this version of the name is retired in the database, which an install
  of the folder then refuses;
- whether `config.toml`'s list of folders and programs can be read, without which
  no start with such a grant goes through;
- whether the children a folder lists are installed;
- anything of a retired bundle;
- rarer refusals of a start: more listed children than the engine takes, a child
  stored without a digest or closed to `local`, a bundle that admits no principal,
  a question that cannot be recorded, more folders and programs than one question
  can name; and what is refused only when a child starts
  (what its parent does not give it, an ambiguous name, its pools, its input, a
  child named without a version that is not listed). A child that the Lua names and
  never starts is `must_change` all the same.

## Ask before an update

Run the **new** program over what the old one has installed:

```sh
new/centurion --json workflow check --installed --configured
```

Run it before the new program does anything else with the database: once the new
version has used it, nothing is new to it and nothing is asked.

A release before 0.5.0 has no such command, and the new program needs no daemon
and no migration for it. Read the answer in this order.

**The check says whether to ask.** At the top, `asks` is true when a person has
to decide about something. Each of `workflows[]`, `unread[]`,
`installed.workflows[]` and `installed` has its own `asks` and its own `say`:
whole lines, each naming the workflow as `name@version` with its folder or
`installed`, what there is to decide or to know, and the runs that wait on it,
as `id (status)`. A subject with `asks` false may still have lines to show. The
text output ends with the same lines, after `ask:` or `note:`.

"The last version" is the Centurion that used the database last, which its store
records; a command that only reads records nothing, and neither does the check.
A database of 0.4.0, which records nothing, is read as 0.4.0. It is unknown
where there is no database, the store is damaged or of another database, a newer
program has used the database, or the record is of a release after this one; then
every change up to this release is new.

| A workflow | Asks |
|---|---|
| Uses a tool that the list says it must change for, of a release after the last version and not after this one | yes |
| Cannot be read in full, and what may be behind it is such a tool | yes |
| Cannot be read at all (`unread`, `cannot_be_read`), and there is such a tool in the list | yes |
| Is refused by an install or a start | yes, unless this release used the database last: a refusal has no release, so it may ask again at each update |
| Could not be checked (`could not check what …`) | yes |
| Uses what was gone before the last version, or what goes after this release | no, and it is said |
| Uses a tool that only behaves otherwise | no, and it is said once of each tool |
| Names a folder or program that is not there, has a blank a start decides, or lists a child that is not installed | no, and it is said |

`installed.asks` is true when the database could not be checked. A run that waits
never makes a question by itself.

The other fields say what was found. Read them in this order.

| In the JSON | Meaning |
|---|---|
| No JSON, exit status not 0 | Could not check at all: nothing is known |
| `installed.state` is `not_checked` | The database could not be read, and `installed.why` says why; a newer program may have used it. Could not check |
| `installed.state` is `no_database` | Nothing is installed |
| `installed.state` is `read` | `installed.workflows` is complete. `installed.older` is true for a database of an earlier release |
| A `verdict` of `must_change` with a finding whose `stops` is true | It stops working with this program. A run that waits on it may still go on: the other findings say what that run can reach |
| `must_change` with no `stops` | The change it names does not stop it yet and is due before `before`. A `cannot_tell` finding may stand beside it |
| `cannot_tell` | Not checked. It does not mean fine |
| `cannot_be_read` | `why` says why |
| `could_use`, `fine` | Nothing to do |
| `waiting_runs` of a bundle | Runs of it that have not ended, each with its `run` and `status` |
| `unread[]` | Folders that could not be read |

A `verdict` is the strongest of a workflow's findings, and `must_change` stands
above `cannot_tell`: **read `findings`**, each with its own `finding`, to know
whether part of a workflow was not checked.

Telling a person's workflows from those Centurion ships: a folder has its path.
An installed bundle has only its name, and nothing stored says where it came
from. What Centurion ships is named `centurion-agent-call` (the library child
bundles) and `example-…` (the examples); a person may use such a name too, and
the `digest` of a bundle installed by 0.4.0 is empty.

Each of `installed.workflows` has `name`, `version`, `admission` (`installed`,
`published` or `retired`), `digest`, `stored_manifest`, `children`, `verdict`, `findings` and
`waiting_runs`. `installed_read` is true when the state is `read` or
`no_database`. The findings have the same fields as those of folders.

## What is read

Of a folder, this; of an installed bundle, the same from what was stored.

The manifest, the entry it names (whatever its name), and the modules that the
entry requires, one through another, also those named `*_eval.lua` or kept
under `testdata/`. Every `.lua` file is read when a module may be required that
the text does not name. The library's text is not read for what it uses: it is judged as above.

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

- **Installed bundles without `--installed`.** A workflow installed with
  `bundle install` from a folder you do not give it is not read.
- **Other databases.** `--installed` reads one; `--database` names another.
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
