# Copy and restore the database

An older `centurion` refuses a database that a newer one has opened, and a newer
one may change what is stored without changing its schema. Copy before you
update, and put the copy back if you return.

```sh
centurion db copy --to ~/copies/before-0.6 --of 0.5.0
centurion db restore --from ~/copies/before-0.6 --for 0.5.0 --check
centurion db restore --from ~/copies/before-0.6 --for 0.5.0 \
  --standing 0.6.0 --keep-aside ~/copies/set-aside
centurion db restore --status
```

Both commands work on two files at once: the engine's database, chosen as every
command chooses it (`--database`, `CENTURION_DATABASE`, `config.toml`, the
default), and Centurion's store (`CENTURION_STORE`, else beside it). Links are
followed, so the files are replaced and not the links; a link that leads
nowhere, as to a disk that is not mounted, is an error and never "no database".
They read and write the files only: no migration is applied.

**Use the newer of the two programs for every `db` command.** An older
`centurion` may not have them: run the newer one from where it is, before the
update and after going back.

`--of` says which Centurion has been using the files; it cannot be read from
them. `--for` must equal it. `--standing` says the same of what stands now.

## A copy

A folder with `engine.db`, `store.db` and `copy.json`, which is written last: a
folder without it is not a copy. Each database is taken with SQLite's backup,
with what is still in its write-ahead log, and checked. `--to` must not exist.
A copy that fails leaves no folder; one that is killed leaves an unfinished one,
which is refused.

`copy.json`, which `db copy --json` also prints:

```json
{"format":"centurion.db-copy.v1","folder":"/…","of":"0.5.0","written_by":"0.6.0",
 "made":"2026-12-30T10:00:00Z",
 "files":[{"name":"engine.db","from":"/…/centurion.db","bytes":4096,"sha256":"…"},
          {"name":"store.db","from":"/…/centurion-store.db","bytes":4096,"sha256":"…"}]}
```

A file that did not exist has `bytes` 0 and an empty `sha256`. A copy set aside
while a restore was unfinished has `"half": true`: its two files may be of
different times, so `--check` and a restore refuse it.

## A restore

It changes nothing and refuses when the folder is not a finished copy, a file is
not what `copy.json` records or fails SQLite's check, `--for` is another version,
the copy was made of other files, a daemon or run is at work, another program has
the database open, there is too little room, or `--keep-aside` exists. Otherwise
it first copies what stands into `--keep-aside`, then writes the new files beside
the old, notes in `<database>.restore.json` what it is doing, writes each old
file's log into it and replaces it. A file the copy does not hold is removed,
after it was set aside. The note is kept beside the file a link leads to, so
every name of the database finds it.

`--check` changes nothing and needs no quiet: a daemon may run. Exit 0 says that
the folder is a sound copy of these files for that version. Whether it can be put
back now is said beside that, so read it before you act on it. `--json`
(`centurion.db-restore.v1`) gives `sound`, `room` (false when there is too little
free space) and `standing`: `sound`, `damaged`, `unknown` or `none`.

A restore with `--json` gives `done`, `restored` and `set_aside`, which is empty
when nothing stood; `--status --json` gives `unfinished`, `null` or `from`, `for`,
`set_aside` and `standing`.

### A damaged database

A restore refuses to replace a database that fails SQLite's check, because it
cannot keep a checked copy of it. To go back anyway, stop everything that uses
it, move the database and the store, each with its `-wal`, `-shm` and
`-journal` files, into a folder of your own, keep them, make an empty file in the
place of each, and run the restore again.

### When it is interrupted

Until the restore ends, only these run: `db restore`, `version`, `serve status`,
`serve stop` and help. Every other command refuses, because the two files may be
of different times. The message names both ways out: run the restore again from
the same copy to finish it, or from the folder in `set_aside` (with `--for` the
version that was standing) to undo it. Each takes a new `--keep-aside`.

What stands half way is kept there too, and is not put back by itself. When it is
damaged, its files are kept as they are, with no `copy.json`, and the restore
goes on: the copy and the first set-aside folder are whole. A nearly full disk
can stop the way out; the message says how much free space is needed.

When nothing stood before the restore began, there is no folder to undo it from.
If the copy is gone too, delete the database, the store and
`<database>.restore.json` (beside the file a link leads to): that is the state
there was.

An earlier `centurion` without these commands does not know the note and is not
stopped by it.

## Daemons and runs

Both commands refuse while a daemon or a run is at work, and stop neither: use
`centurion serve stop` first. They take the locks of the name given and of the
file it leads to, and they also refuse when a program has read from a database
and still holds it open, so a daemon started under a third name is found too. A
hard link to the database is not followed to the note of an unfinished restore:
give the database one name. Waiting runs stay in the database. A program that
has to keep daemons off across a step of its own locks
`<database>.serve.lock` and `<database>.centuriond.lock` with `flock` and passes
the open descriptors with `--serve-lock-fd` and `--work-lock-fd`; the locks stay
with it when the command ends.

Centurion's own commands are kept out while a restore runs. Another program that
uses SQLite on these files is not: one that opened a database before the restore
without reading from it, or opens it during the restore, is not noticed, and what
it writes can damage the restored file. Close such programs first. What stood
before stays whole in `--keep-aside`.

A database or store that another file is moved over while the restore runs stops
it before that file is replaced; finishing it sets the file aside.

## Exit codes

0 when done. 1 when refused or failed, with `error: <code>: …`; the codes are
`busy`, `no_database`, `exists`, `no_room`, `not_a_copy`, `damaged`,
`other_files`, `other_centurion`, `unfinished` and `failed`. Nothing was changed
unless the message says that a restore is unfinished. 2 when options are missing
or do not go together.

## Old copies

Nothing removes a copy. Each is about the size of the database. Remove a folder
yourself when you need it no more; one that was set aside may hold runs that are
nowhere else.

Before you, or a program of yours, delete an older copy, make sure the one you
keep is whole:

```sh
centurion db restore --from <the copy you keep> --for <its version> --check
```

Exit 0 says that the folder is a finished copy, that each file is what
`copy.json` records and passes SQLite's check, and that it was made of the files
selected now. It holds on a full disk too. It changes nothing and may run beside
a daemon. On any other exit, delete nothing. A folder without `copy.json` is not
a copy. `db copy` exiting 0 has made the same checks of the files it wrote.
