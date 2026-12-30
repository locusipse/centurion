# Back up and restore the database

An older `centurion` refuses a database that a newer one has opened, and a newer
one may change what is stored without changing its schema. Back up before you
update, and put the backup back if you return.

```sh
centurion db backup
centurion db restore --check
centurion db restore
centurion db restore --from <folder>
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

## Which version used the files

No version is passed in. A command that may open the database writes its own
version into the store first, when the last one written is another. `db backup`,
`db restore`, `db status`, `version`, `serve status`, `serve stop` and help write
nothing, and nothing is written while a daemon serves the database: the daemon
wrote its own when it started. A store with no version written is Centurion
0.4.0's when neither file has a migration newer than 0.4.0 applies, and
`unknown` otherwise.

## A backup

A numbered folder in `backups/<database>/` beside the database, with
`engine.db`, `store.db` and `copy.json`, which is written last: a folder without
it is not a backup. Each database is taken with SQLite's backup, with what is
still in its write-ahead log, and checked. A backup that fails leaves no folder;
one that is killed leaves an unfinished one, which is refused.

`copy.json`, which `db backup --json` also prints:

```json
{"format":"centurion.db-backup.v1","folder":"/…","version":"0.5.0","written_by":"0.6.0",
 "made":"2026-12-30T10:00:00Z","kind":"backup",
 "database_id":"2026-11-01 09:00:00","store_id":"2026-11-01 09:00:01",
 "files":[{"name":"engine.db","from":"/…/centurion.db","bytes":4096,"sha256":"…"},
          {"name":"store.db","from":"/…/centurion-store.db","bytes":4096,"sha256":"…"}]}
```

`version` is the Centurion that last used the files. The two ids are when each
database was begun. A file that did not exist has `bytes` 0 and an empty
`sha256`. What a restore sets aside has the kind `set-aside`, and one set aside
while a restore was unfinished has `"half": true`: its two files may be of
different times, so it is never put back.

After it, `db backup` removes the older backups that the new one certainly
replaces, and says of each what became of it. All of these must hold: the new one
passes its check; both were made of the same database and the same store (by when each was begun and, where the
older has one, the store's random mark); the new
one holds every run of the older with at least as many events; and both are of the
same version, or backups of two newer versions are there. So the newest backup of
each of the last two versions stays. Anything else is kept, and what a restore
set aside is never removed.

## A restore

Without `--from` it takes the backup of these files, when there is exactly one
of a known version. When there are several it lists them and changes nothing:
name one with `--from`. What was set aside is never taken without being named.

A backup of another version than the program's is asked about first:

```text
This backup is from 0.4.0, but this is Centurion 0.6.0.
```

`--yes` answers it, for scripts. Without a terminal and without `--yes` it
refuses.

It changes nothing and refuses when the folder is not a finished backup, a file
is not what `copy.json` records or fails SQLite's check, the backup was made of
other files, a daemon or run is at work, another program has the database open,
or there is too little room. Otherwise it first copies what stands into the next
folder of `backups/<database>/`, then writes the new files beside the old, notes
in `<database>.restore.json` what it is doing, writes each old file's log into it
and replaces it. A file the backup does not hold is removed, after it was set
aside.

`--check` changes nothing and needs no quiet: a daemon may run. With `--json`
(`centurion.db-restore.v1`) it gives `backups`, each with `folder`, `version`,
`made`, `bytes`, `sound`, `problem` and `room`; `chosen`, the folder a restore
without `--from` would take, or `null`; `standing` (`sound`, `damaged`,
`unknown` or `none`) and `standing_version`. With `--from` it checks that folder
alone and exits 1 when it cannot be put back. A program that checks and then
restores names the folder it checked, with `--from`.

A restore with `--json` gives `done`, `restored`, `version` and `set_aside`,
which is empty when nothing stood; `--status --json` gives `unfinished`, `null`
or `from`, `for`, `set_aside` and `standing`.

### A damaged database

A restore refuses to replace a database that fails SQLite's check, because it
cannot keep a checked copy of it. To go back anyway, stop everything that uses
it, move the database and the store, each with its `-wal`, `-shm` and
`-journal` files, into a folder of your own, keep them, make an empty file in the
place of each, and run the restore again.

### When it is interrupted

Until the restore ends, only these run: `db restore`, `version`, `serve status`,
`serve stop` and help. Every other command refuses, because the two files may be
of different times. `db restore` finishes it; `db restore --from <set_aside>`
undoes it. A backup of another version is asked about here too.

What stands half way is kept, and is not put back by itself. When it is damaged,
its files are kept as they are, with no `copy.json`, and the restore goes on: the
backup and the first set-aside folder are whole. A nearly full disk can stop the
way out; the message says how much free space is needed.

When nothing stood before the restore began, there is no folder to undo it from.
If the backup is gone too, delete the database, the store and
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
before stays whole in its set-aside folder.

A database or store that another file is moved over while the restore runs stops
it before that file is replaced; finishing it sets the file aside.

## Exit codes

0 when done. 1 when refused or failed, with `error: <code>: …`; the codes are
`busy`, `no_database`, `exists`, `no_room`, `not_a_copy`, `damaged`,
`other_files`, `no_backup`, `several`, `unconfirmed`, `unfinished` and `failed`.
Nothing was changed unless the message says that a restore is unfinished. 2 when
options do not go together.

## Old backups

Each backup is about the size of the database, so two versions take twice that
and more while some are kept for another reason. Remove a folder yourself when
you need it no more; one that was set aside may hold runs
that are nowhere else.
