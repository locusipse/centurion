# Folders and programs a run may be granted

A bundle's `needs` can name folders and programs of this machine. Centurion
starts such a run only when `config.toml` lists them. The first time, the run
waits and a person is asked.

## The question

A start whose bundle needs something that is not listed creates the run, which
takes no step, and puts one gate on it: `start.grants`, named `grants`, naming
the bundle and everything that is missing.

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

## What is listed

```toml
[grant_folder."acme"]
path = "/Users/me/work/acme"

[grant_program."make"]
path = "/usr/bin/make"
```

The file is `config.toml` in Centurion's home (`$CENTURION_HOME`, else
`~/.centurion`). The quoted label only names the entry; you may add entries by
hand.

- A folder covers itself and everything under it, for every workflow.
- A program covers that one file. A folder never covers a program.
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

`centurion eval`, replayed or live, needs the same list. Before the first case
it asks one question that names everything the evals need and the list does not
hold, with the evals that need each, and takes the typed `yes`. With no terminal, or any other answer, nothing
runs; the message gives the lines to add to `config.toml`.

## Taking an approval back

```sh
centurion grant list                # kind, label, path; --json for centurion.grants.v1
centurion grant remove <label>
```

Removing needs no confirmation. Open runs keep what they were granted. There is
no command that adds: approve a question, or edit the file.

## What it does not stop

The list fixes which program a grant names and where the work starts. It does
not stop a program from reading or changing files elsewhere, or from starting
other programs. Paths are checked when a run starts, not while it runs: a link
moved afterwards is followed. The programs of the model vendors are not listed.
Scripts run by hand do not go through the list.

The typed `yes` keeps a command without a terminal from approving. It does not
stop a program that imitates a terminal, that speaks to the daemon itself, that
edits `config.toml`, or that runs `centurion` with another `CENTURION_HOME`,
whose list it wrote, while no daemon serves the database: what runs as you is
you.

## After an update

- Stop the daemon that the older version left running:
  `centurion serve stop --database <database>`.
- Runs that were already open are not asked about.
- Your `config.toml` has no list yet, so the next start of each workflow that
  needs a folder or program asks once. A list that cannot be read refuses those
  starts and names the file and line.
