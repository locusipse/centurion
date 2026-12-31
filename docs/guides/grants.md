# Folders and programs a run may be granted

A bundle's `needs` can name folders and programs of this machine. Centurion
starts such a run only when `config.toml` lists them for that workflow, in
exactly its present form. The first time, the run waits and a person is asked.

## The question

A start whose bundle needs something that is not listed creates the run, which
takes no step, and puts one gate on it: `start.grants`, named `grants`. It names
the bundle, its version and the start of its digest, the workflows it starts,
and everything that is missing. When the list has that path for the same name in
another form, it says which changed.

`centurion run start`, `centurion delivery start` and the workflow translator's
`--run` say what to type for a run that waits this way; when several wait, one
line counts them and names the newest.

```sh
centurion gate list <run>
centurion gate approve <id>     # shows the question; type yes
centurion gate reject <id>      # the run fails with grant_refused
```

Approving needs a terminal and the typed word `yes`. It is refused without one.
Rejecting asks for nothing. A screen or tool that answers gates through the
daemon shows the question as an approval gate and answers it with
`centurion.gate.answer`; a delegated actor cannot, and neither can a workflow.
`centurion interaction answer` refuses it.

Nothing is approved with nobody there: the run waits, up to its deadline.

An approval adds what was named to `config.toml`, then admits the run. If the
file cannot be written, nothing is approved and the question stays open. If the
run cannot then be admitted (its bundle was retired meanwhile, say), or the
program ends between the two, the question stays open with the lines already in
the file: approving again only admits, and `centurion grant remove` takes them
out.

## Which workflow an approval holds for

An approval holds for one workflow, as it was when it was approved:

- its name and version;
- its digest: the manifest and the bundle's own Lua files;
- every workflow it lists in `children`, also through those, each by name,
  version and digest.

Change any of these and the next start asks again. Another workflow that needs
the same folder is asked about too. The modules that Centurion itself gives a
bundle are not part of the digest, so an update of Centurion alone asks nothing.

A start that needs a folder or program is refused when a listed child is not
installed: it could be installed later, under an approval that never named it.
It is also refused when the bundle or a child was installed before digests were
kept. Install that one again under a new version.

An install of a version that is already installed keeps the copy of
Centurion's modules that the first install stored. `bundle install` and
`workflow install` say so when that copy differs from the present one, or lacks
a module the runs need. A new version takes the present ones. The
question of a held start also names a workflow, or one it starts, that runs with
such an older copy.

## What is listed

```toml
[grant_folder."build acme"]
path = "/Users/me/work/acme"
workflow = "build@2"
digest = "<64 hex characters>"
children = "<64 hex characters>"   # left out when it starts none

[grant_program."build make"]
path = "/usr/bin/make"
workflow = "build@2"
digest = "<64 hex characters>"
```

The file is `config.toml` in Centurion's home (`$CENTURION_HOME`, else
`~/.centurion`). The quoted label only names the entry. An entry without a
workflow or a digest, with a digest of another form or with an unknown key
holds for nothing, and `grant list` says why. To write one by hand, take the two
digests from `centurion workflow digest <folder>`; `children` there is what the
entry's `children` takes. A workflow that starts one its folder does not hold has
no digest over them there: the column shows `-` (in JSON `children_sha256` is
empty) and `missing` names what is not found. Do not write such an entry by hand:
approve the question, which writes it.

- A folder covers itself and everything under it, for the entry's workflow.
- A program covers that one file. A folder never covers a program. A
  [script](#scripts-of-the-folder) is covered by its entry, label and all.
- A start resolves links and `..` in what the bundle names, and the question
  shows and stores the resolved path. An entry is compared as it is written, so
  write resolved paths by hand (`realpath`). A link that later leads elsewhere,
  or a program updated to a new versioned path, is asked about again.
- A path that does not exist, is relative, is over 1024 bytes, ends in a space
  or holds a control or direction character refuses the start.
- The home folder and what holds it are asked about like any folder, and the
  question says that approving gives everything in your home folder. A path that
  leads to the whole disk, as `/System/Volumes/Data` does, is said to give that.
  They are told by the folder itself, not by how its path is written. No grant
  can name `/`: every capability refuses it.

## Scripts of the folder

A `process.exec` grant may name, beside absolute paths, a script that lies in
the folder a command runs in:

```json
"programs": ["/usr/bin/make", "PRJ-1/web:./scripts/check"]
```

The entry is `<label>:./<path>`. The label says whose script is meant, such as
one repository's: two repositories have two files at one path. Centurion
compares it and reads nothing into it. It is 1 to 128 letters, digits and
`._/-`, and does not start with `/`. The path is `./` and one part or more,
none of them `.` or `..`. The whole entry is at most 1024 bytes.

A call names the script by the whole entry, label included, as `argv[0]`. A
bare name never stands for a script.

```json
{"argv": ["PRJ-1/web:./scripts/check", "--fast"], "cwd": "copy-1"}
```

The file is looked up in the call's working directory, at every call, so it need
not exist when the run starts, and a script that the run has changed runs as
changed. The call fails when there is no such file (`script_missing`), when a
link leads out of that directory (`script_outside_folder`), and when it is not
an executable file (`script_not_executable`). A script that is text needs a
`#!` line; it gets its full path as `$0`.

A script is also refused (`program_not_granted`) when its full path looks like a
vendor agent's: a folder or file named `claude`, `codex`, `claude-code`,
`@anthropic-ai` or `@openai`, or a file whose name starts with `claude-` or
`codex-`. The name alone decides, so a project's copy below a folder named
`claude` or `codex` cannot run its own scripts. Give such a copy another name.

The question names the entry and says that its path and label are approved, not
a file: it is looked up at each call, and **its content can change with each
run**. Approving it approves whatever that file holds when it runs, as approving
`make` approves whatever the `Makefile` says. The label is the one the start
gave; Centurion does not check that the folder is that repository's. `config.toml` keeps
the entry as it is written:

```toml
[grant_program."build check"]
path = "PRJ-1/web:./scripts/check"
workflow = "build@2"
digest = "<64 hex characters>"
```

The approval holds for that label and path only: another label is asked about.
`centurion eval --allow-program 'PRJ-1/web:./scripts/check'` allows one for an
eval. A Centurion without scripts refuses the list that holds such an entry and
names the file and line, so no run that needs a folder or program starts there
until the entry is removed.

## A folder a command works in

A call of `process.exec` or `centurion.check@1` may ask that the folder it runs
in be held, with `"hold_folder": true`. It is off by default, and a call without
it locks nothing.

```json
{"argv": ["PRJ-1/web:./scripts/check"], "cwd": "copy-1", "hold_folder": true}
```

While the command runs, it and Centurion hold a shared lock (`flock`) on its
working directory, the resolved `cwd`. No file is made. The system frees it when
the last process that holds it ends, also when Centurion was killed. Commands in
one directory run side by side. With `remove_new_files`, the check's git calls
hold it too.

A program that wants to know that nothing works there any more, before it
removes a copy or uses it again, opens the directory and takes the exclusive
lock:

```python
folder = os.open(path, os.O_RDONLY)
fcntl.flock(folder, fcntl.LOCK_EX)   # or with LOCK_NB, to only ask
```

- Lock the directory that was the call's `cwd`. A lock on the directory above it
  says nothing about a command below.
- Wait with a time limit: a background process that a command left behind holds
  the lock until it ends.
- The lock stops only programs that ask for it. A locked directory can still be
  changed or removed.

### A step tried again

The engine tries a step again when the process that ran it ended: a step that
`workflow.activity` calls without options is run again after a crash, and the
command of the lost attempt may still be at work. A call with options and no
`retry` has one attempt and fails instead.

A held call of a second or later attempt first waits until nobody else holds the
directory, within its own time limit, and then fails with `folder_in_use`. It
never starts beside a survivor. The wait counts against the command's time. It
also waits for a process that an earlier command of the same attempt left
behind, and for another command held in the same directory.

A call of a first attempt runs beside other held commands. It waits up to two
seconds for one who holds the directory exclusively, as one who only asks does
for a moment, and then fails with `folder_in_use`.

With `remove_new_files`, each of the check's git calls may wait too, at most the
call's `deadline_ms`, which then also limits the git call itself. A call whose
directory was removed or replaced while it waited fails with `folder_replaced`.

A call that asks and cannot have it does not run: `folder_lock_failed` says why,
also on a file system without locks.

**A held command must not lock its own directory.** An exclusive `flock` on it,
as `flock . make` takes, or `centurion grant remove` where the directory holds
`config.toml`, waits for the lock the command itself holds, until the call's
deadline; the result then says only `timed_out`. Leave `hold_folder` out for
such a command, or have it lock a file.

### What a caller has to keep

A command of a later attempt never shares a copy with one that still runs only
when the workflow and whoever removes its copies keep all of this:

1. Every command that works in a copy sets `hold_folder`. A repeated step
   without it runs beside the first.
2. Every command of a copy has the same `cwd`, best the copy's top folder, and
   the removal locks that folder. The lock is on `cwd` only: a repeated command
   in `copy/a` does not wait for a survivor in `copy/b`, and a lock on `copy`
   says nothing about either.
3. A new step, a new run, a resumed run and a run after `db restore` get a copy
   under a new name, never one used before. Their calls are first attempts.
4. The step that makes a copy is a command too. Cut off and repeated, it runs in
   a folder above the copy, which the lock on the copy does not cover: let it use
   a new name at each try, or write under a name of its own and rename.

### What the lock does not tell

A free lock does not prove that nothing works in the directory:

- A background program that closed its open files is not seen: once the command
  has ended, Centurion lets go, whatever it started. A daemon that a command
  starts usually does this.
- When Centurion was killed, the same holds for a program that closed its files
  while the command still runs, and for one that left a background process and
  ended. Python and Node close them for the processes they start.
- A command can release the lock itself, for itself and for Centurion, with
  `flock(…, LOCK_UN)` on the descriptor it inherits.

## Agent grants

The first word of each command prefix of an `agent.run` grant is a program, and
is asked about and listed like the programs of `process.exec`. A bare word is
looked up on the `PATH` an agent's commands get
(`/usr/bin:/bin:/usr/sbin:/sbin:/opt/homebrew/bin:/usr/local/bin`); one that is
not found there, or a relative path, refuses the start. The question shows each
whole prefix under its program, names the vendors the grant allows and says what
commands the agent can run. A path that leads to `/` refuses the start.

A limit: the agent's own shell may have another `PATH`, taken from your shell's
start files, so a bare word may run another file than the one the question
names. Write a prefix's first word as an absolute path when the file matters.

- The vendor's own program (`claude`, `codex`) is not listed: it is the one this
  machine has.
- A listed program may start others. A shell or an interpreter as a prefix runs
  whatever it is given.
- With `commands.codex.any_in_sandbox`, the list does not fix which programs
  run. The question says so, but a start whose folders and programs are all
  listed asks nothing, whatever the agent may run.

## Evals

`centurion eval`, replayed or live, neither reads nor writes the list. What an
eval's grants name is allowed for that one command only:

```sh
centurion eval ./agents --allow-folder ~/work/acme --allow-program /usr/bin/make
```

`--allow-folder` covers that folder and what is below it, `--allow-program` one
program file; both are resolved, and both repeat. What the flags do not cover is
asked about once, before the first case, with the evals that need each, and takes
the typed `yes`. With no terminal, or any other answer, nothing runs; the message
gives the flags to add. Nothing is stored.

A start refuses a workflow that lists a child which is not installed, but an eval
whose needs are allowed starts it. The refusal keeps a stored approval from
reaching a child installed later under that name; an eval stores nothing and uses
a database of its own, so no other child can arrive in it.

## Taking an approval back

```sh
centurion grant list                      # by workflow; --json for centurion.grants.v1
centurion grant remove <label>
centurion grant remove --workflow build   # or build@2
```

`grant list` groups entries by workflow and says for each group whether it
`holds`, is in `other form`, is `not in a listed folder`, or has a `child not in
a listed folder`, going by the [workflow folders](workflow-folders.md)
`config.toml` lists. A bundle installed from elsewhere is not in one, and its
approval holds all the same. `child not in a listed folder` says that the folders
show the workflow as approved but not all it starts, so they cannot say whether
the entry holds.

Removing needs no confirmation. Open runs keep what they were granted.

## Carrying approvals to a new version

An installer that replaces a folder of workflows can keep what a person
approved:

```sh
centurion grant carry --from <old folder> --to <new folder>
```

For each entry that is exactly a workflow of `--from`, the same path is added for
the workflow of the same name in `--to`. Old entries stay. Each workflow is taken
by itself, and what can be carried is added in one edit. A workflow with
approvals that cannot be carried is named with the reason and asks again at its
next start:

| `reason` | |
|---|---|
| `no_target` | `--to` has no workflow of this name |
| `child_missing` | it, old or new, starts one that its folder does not hold, such as one of another folder |
| `not_listed` | no folder listed in `config.toml` holds the new one, by its digests, under its name and version |
| `no_digest` | it, or one it starts, has no content digest |

It asks nothing and exits 0 when it has done this, also when some or all were not
carried; 1 when a folder or `config.toml` cannot be read or the file cannot be
written; 2 without both folders. `--json` (`centurion.grant-carry.v1`) gives
`added`, `not_carried` (`workflow`, `to`, `reason`, `why`, `missing`) and
`problems`, the workflows of the two folders that could not be read. No other
command adds an entry without a question.

`centurion workflow digest <folder> [--json]` prints what these commands compare:
each workflow's name, version, digest, the digest over the workflows it starts
and any that are missing from the folder (`centurion.workflow-digests.v1`). It
opens no database and no `config.toml`.

## What it does not stop

The list fixes which program a grant names and where the work starts. It does
not stop a program from reading or changing files elsewhere, or from starting
other programs. Paths are checked when a run starts, not while it runs: a link
moved afterwards is followed. A script is looked up at each call and fixed by
its path and label only. The programs of the model vendors are not listed.
Scripts run by hand do not go through the list.

The typed `yes` keeps a command without a terminal from approving. It does not
stop a program that imitates a terminal, that speaks to the daemon itself, that
edits `config.toml`, or that runs `centurion` with another `CENTURION_HOME`,
whose list it wrote, while no daemon serves the database: what runs as you is
you.

`centurion grant carry` adds approvals without a terminal. Whoever can edit a
listed folder and run the command can approve a changed workflow for what the old
one was allowed, as whoever can edit `config.toml` can.

## After an update

- Stop the daemon that the older version left running:
  `centurion serve stop --database <database>`.
- Runs that were already open are not asked about.
- Your `config.toml` has no list yet, or one whose entries name no workflow,
  which hold for nothing: the next start of each workflow that needs a folder or
  program asks once. A list that cannot be read refuses those starts and names
  the file and line.
- A bundle with Lua modules, installed before digests were kept, needs a new
  version before it can be approved.
