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

No version is passed in. A command that writes the engine's database first
writes its own version into the store, and so does a daemon before it opens the
database. The newest version ever written is the one that counts. A command that
only reads writes nothing, unless it makes the database: then it writes its
version afterwards. When the engine's database lacks a migration of this
program, so that reading would change it, a reading command refuses with
`older_database`: run the two commands it prints, `db backup`, then `db
migrate`. A command that writes, or a new daemon, migrates without asking, so
back up first. Nothing is written while a daemon serves the database: that
daemon wrote its version when it started, unless it is of a Centurion without
this record, such as 0.4.0, which still runs after an update until it is
stopped.

With `CENTURION_STORE` naming another file, the version is written there and
into the store beside the database, when there is one. A database named as a
`file:` URI is refused (`database_uri`).

A store with no version written is Centurion 0.4.0's when neither file has a
migration newer than 0.4.0 applies, and `unknown` otherwise. A store that names
another database is `unknown` too, as after the folder of both was moved, until
[`db rejoin`](#after-a-move-or-a-copy). While it is, every backup of it is
`unknown`: each is kept, and restored only when named with `--from`. A backup
made in the old place stays one of other files after a rejoin too.

## After a move or a copy

The store names the engine database it belongs to by path. After both were
moved, or copied, a daemon, every command that writes the store and every
command that starts, answers, moves or pauses runs, or says who may, refuse it
with `store_mismatch`, also with `--local` or `--daemon never`: such a command
would work on every run of the database that is due. Nothing is written or
started by a refused command. They refuse in the same way where the store is
there and a newer Centurion wrote it (`version_skew`) or it cannot be read.
Commands that only read go on working, and so do `run cancel`, `run
prune-effects`, `db migrate`, `bundle install`, `publish` and `retire`,
`workflow install`, `grant carry` and `remove` and `pool run`, none of which
starts or moves a run. A home with no store, or whose store names no database,
is not refused. Neither this nor a daemon notices a `CENTURION_STORE` that names
a file that is not there, or a database named by a link from another folder: the
store beside the real database is then not looked at.

**Copy or move a home only after its daemon has stopped, with every file beside
the database.** A database copied without its `-wal` holds an older state, and
nothing can tell: runs that had started or ended are missing or open again. A
log left beside a database that was since replaced cannot be told from its own.

`db rejoin` writes the new path:

```sh
centurion db rejoin --check   # what it would do, and every unfinished run
centurion db rejoin
```

`--check` changes nothing and makes no file. `--json` is
`centurion.db-rejoin.v1`: `done`, `database`, `store`, `remembered` (the path
the store names), `state` (`belongs`, `other_database`, `unnamed`, `no_store`),
`would` (`rewrite`, `nothing`, `refused`), `held`, `refusal` (`code` and
`message`), `compared` (whether there was a database at `remembered`),
`at_remembered` (what was found there: `nothing`, `engine_database`,
`not_engine_database`, which holds no runs, or `null` where nothing was read),
`unfinished` (`id`, `root_run_id`, `workflow`, `version`, `state`, `principal`;
the runs of every principal), `shared` (a run unfinished here that the database
at `remembered` holds too, with `here` and `there`), `missing` (how many of the
runs the store names are not in this database) and `uncompared_runs`. It exits 0
when done, when there is nothing to do and when a `--check` finds that it would
succeed, else 1.

The two belong together when the runs that the store's rows name are in the
database. A row may outlive its run, or come before it, so some may be missing:
then, and where the rows name no run, the store must also be the one beside the
database. A store none of whose runs is there is refused. While there is still a
database at the old path, only `<stem>-store.db` beside this database is taken:
any other may be the old one's. That database is only read. The store gets the
new path and, where its record of versions cannot be trusted, the mark
`unknown` (below), in one transaction; a second call has nothing to do. The lock
descriptors are as for `db backup`.

**Where there is nothing at the old path, no comparison is possible.** A home
that was moved looks the same as one of two copies whose original is gone. The
command says so and counts the unfinished runs (`uncompared_runs`): no other
copy of the home may go on with them. The same holds where there is no store, or
the store names no database: there is no other path to compare with. The command
exits 0, as a home that never had a store is an honest one.

For `store_not_beside`, do what the message says in its order: first put a copy
of the store beside the database, then unset `CENTURION_STORE`. Without the
store the command has nothing to refuse, and the same run could be finished in
both homes.

Where it refuses, nothing is changed, and one code is given, the first of:

| Code | When |
|---|---|
| `unfinished` | A restore of this database is unfinished |
| `no_database` | There is no database file |
| `not_engine_database` | The file is a database, but not one of the engine |
| `unreadable` | This database or the store cannot be read, or a newer Centurion wrote the database |
| `old_unreadable` | What is at the old path cannot be read |
| `store_not_beside` | There is a database at the old path, and the store is not the one beside this database |
| `unrelated` | None of the runs that the store names is in this database |
| `cannot_tell` | Some or all of the runs cannot speak for the two, and the store is not beside the database |
| `shared_runs` | A run could go on in both places |
| `busy` | A daemon or a run holds this database |
| `old_in_use` | A daemon or a run holds the old database |

For `shared_runs`, the message gives the commands. For each run that is to go on
in the old home, or has ended there, cancel it here: `centurion --database
<database> --principal <owner> --daemon never run cancel <id>` works before the
rejoin, and the old home needs nothing. To finish a run in the old home instead,
do it there with the Centurion of that home, not this one, and then cancel it
here: a newer `centurion` that writes to the old database migrates it, and the
older one can no longer open it. The cancel migrates this database, if it is
older, so it comes before the backup you might take after the rejoin. It writes
no version into a store of another database. So where the record names another
version than this program and the database's schema is newer than 0.4.0's,
whether or not a cancel ran, the rejoin marks the record as not to be trusted:
backups are labelled `unknown`, not with an older version, until a command
records itself. Where you copied a home that is still in use, finish the runs
there, with its Centurion, and copy again. No option overrides a refusal.

A database with a write-ahead log that no daemon holds is read from a private
copy in the folder for temporary files (`TMPDIR`), in a `centurion-rejoin-*`
folder only you can read; the engine makes its own for the database, named
`centurion-engine-runs-*`. It is removed before the command ends, also after
Ctrl-C or SIGTERM, which wait for the read under way. A second Ctrl-C (or
SIGTERM or SIGHUP) ends it without that wait; it can take a second or two, so
press again if it goes on. That, and SIGKILL, may leave either folder, which can
hold a whole database: remove it yourself.

## A backup

A numbered folder in `backups/<database>/` beside the database, with
`engine.db`, `store.db` and `copy.json`, which is written last: a folder without
it is not a backup. Each database is taken with SQLite's backup, with what is
still in its write-ahead log, and checked. A backup that fails leaves no folder;
one that is killed leaves an unfinished one, which is refused and which the
next `db backup` removes.

`copy.json`, which `db backup --json` also prints, adding what became of the
older backups: `removed`, each with `folder`, `version` and `made`, and `kept`,
each with those and the `reason`. Both are empty when there was nothing, and
`version` and `made` are `null` for an unfinished copy. What a restore set aside
is in neither list. The same is said as text on standard error.

```json
{"format":"centurion.db-backup.v1","folder":"/…","version":"0.5.0","written_by":"0.6.0",
 "made":"2026-12-30T10:00:00Z","kind":"backup",
 "database_id":"2026-11-01 09:00:00","store_id":"2026-11-01 09:00:01",
 "store_mark":"5f0c…",
 "files":[{"name":"engine.db","from":"/…/centurion.db","bytes":4096,"sha256":"…"},
          {"name":"store.db","from":"/…/centurion-store.db","bytes":4096,"sha256":"…"}]}
```

`version` is the Centurion that last used the files. The two ids are when each
database was begun. A file that did not exist has `bytes` 0 and an empty
`sha256`. What a restore sets aside has the kind `set-aside`, and one set aside
while a restore was unfinished has `"half": true`: its two files may be of
different times. It is put back only when named with `--from`.

After it, `db backup` removes the older backups that the new one certainly
replaces, and says of each what became of it, or why it was kept. All of these
must hold: the new one passes its check; both were made of the same database and
store (by when each was begun and, where the older has one, the store's random
mark); the new one holds every row of the older one's store, word for word, and
every key of the older one's database, so every run and every one of its events;
and both are of the same version, or backups of two newer versions that pass
their check are there. So the newest backup of each of the last two versions
stays. An older backup that holds anything else is kept: after a state was put
back, or a file was copied by hand, and also where Centurion itself changed or
removed a row since, as a grant taken back. What a restore set aside is never
removed.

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
`unknown` or `none`, whatever the backups are), `standing_version` (`null` when
`standing` is `none`) and `sound`,
whether any listed backup can be put back. `backups` are the newest first. It
exits 1 when none can, so also when there is no backup; with `--from` it checks
that folder alone. A program that checks and then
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

What stands half way is set aside and named, and `db restore --from` puts it
back; it is never taken by itself. A restore that was stopped after it had
replaced both files is over: only its note is left, and no command heeds it.

When what stands half way is damaged, its files are kept as they are, with no `copy.json`, and the restore goes on: the
backup and the first set-aside folder are whole. A nearly full disk can stop the
way out; the message says how much free space is needed.

If the folder was moved while a restore was half way, the commands say so: move
it back first. Where the old place can't be made again, no command can go on; do
it by hand, with no `centurion` running. In the folder's new place, remove
`<database>.restore.json`, the database, the store and the files beside either
that end in `-wal`, `-shm` or `.restore-new`. Then copy `engine.db` to the
database's place and `store.db` to the store's, both from one folder: the
set-aside folder, for what stood before the restore, or the backup.

When nothing stood before the restore began, there is no folder to undo it from.
If the backup is gone too, delete the database, the store and
`<database>.restore.json` (beside the file a link leads to): that is the state
there was.

An earlier `centurion` without these commands does not know the note and is not
stopped by it.

## Daemons and runs

A restore also waits a few seconds for the commands that have the database
open, such as a `run watch`, and refuses with `busy` while one stays. A command
started during a restore waits as long, then refuses. The lock is
`<database>.use.lock`.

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

Each backup is about the size of the database, so two versions take twice that,
and more while some are kept for another reason. Such a backup stays until you
remove it: no command does. To remove one, delete its numbered folder,
`<folder of the database>/backups/<database file name>/<number>`, the path that
`db backup` prints. That is safe when no restore is unfinished (`db restore
--status`) and you need neither its version nor what only it holds. A folder that
was set aside may hold runs that are nowhere else.
