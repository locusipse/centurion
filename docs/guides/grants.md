# Folders and programs a run may be granted

A bundle's `needs` can name folders and programs of this machine. Centurion
starts such a run only when `config.toml` lists them. The first time, the run
waits and a person is asked.

## The question

A start whose bundle needs something that is not listed creates the run, which
takes no step, and puts one gate on it: `start.grants`, named `grants`, naming
the bundle and everything that is missing.

`centurion run start`, `centurion delivery start` and the workflow translator's
`--run` say what to type for a run that waits this way.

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
program ends between the two, the question stays open with the lines already in
the file, and approving again only admits.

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
- The home folder, `/` and what holds the home folder are refused rather than
  asked about. To allow one, add it by hand; it then covers all below it.

```sh
centurion grant list                # kind, label, path; --json for centurion.grants.v1
centurion grant remove <label>
```

Removing needs no confirmation. Open runs keep what they were granted. There is
no command that adds: approve a question, or edit the file.

## What it does not stop

The list fixes which program runs and where it starts. It does not stop a
program from reading or changing files elsewhere. Paths are checked when a run
starts, not while it runs. The programs of the model vendors and the command
prefixes of an agent grant are not listed here. Scripts run by hand do not go
through the list.

The typed `yes` keeps a command without a terminal from approving. It does not
stop a program that imitates a terminal, that speaks to the daemon itself, or
that edits `config.toml`: what runs as you is you.

## After an update

- Stop the daemon that the older version left running:
  `centurion serve stop --database <database>`.
- Runs that were already open are not asked about.
- Your `config.toml` has no list yet, so the next start of each workflow that
  needs a folder or program asks once. A list that cannot be read refuses those
  starts and names the file and line.
