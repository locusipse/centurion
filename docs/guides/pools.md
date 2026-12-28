# Limit how much heavy work runs at once

A **pool** is a named number of slots on one machine. A step of a run, or a
command line outside any run, takes slots before it starts and gives them back
when it ends. Work that finds no free slot waits its turn. Work that states
nothing starts at once.

Centurion starts and kills nothing to keep the limit: it only delays the start
of work that asked. A program that takes no slot is not limited.

## Set the pools

In `config.toml` under `$CENTURION_HOME` (default `~/.centurion`):

```toml
[pools]
heavy = 1
gpu = 2
```

Each key is a pool's name (1 to 64 characters of `a-z`, `0-9`, `_` and `-`)
and its value the number of slots, from 1 to 1000000. `heavy` exists with
capacity 1 when it is not named. A wrong value is refused like any other in the
file, and the error names the key.

The pools are set when the daemon starts, so a changed capacity takes effect at
the next start: run `centurion serve stop`, and the next command starts a
daemon with the new one. A command that runs work in its own process
(`--daemon never`, `--local`) sets them when it starts. A command that only
reads changes nothing.

## In a workflow

A step says what it uses in the options of its activity call:

```lua
workflow.activity("test", "centurion.check@1", input, { uses = { heavy = 1 } })
wf.agent("Run the tests and fix what fails.", { model = "sonnet", uses = { heavy = 1 }, ... })
```

`wf.agent`, `wf.model`, `wf.tool_loop` and a tool made with `wf.tool` take
`uses`; an item of `wf.parallel` does not. The bundle's manifest names the
most its runs use of each pool, and `engine_version` is `lua-5.5-v12` or later:

```json
"engine_version": "lua-5.5-v12",
"pools": { "heavy": 1 }
```

A bundle can use only what its manifest states, and a start is refused
(`pool_unavailable`) when the machine has no such pool or not that many slots.
On an older surface the run fails with `invalid_argument`, `unknown option
uses`. A call that waits for its slot is not running: its attempt's time limit
starts when it gets the slot.

## Outside a run

```sh
centurion pool run -- make test-all
centurion pool run --pool gpu --slots 2 -- ./train.sh
```

`pool run` waits for the slots, saying on stderr that it waits and behind whom,
then runs the command line with the caller's standard streams, environment and
directory. It writes nothing to stdout. It passes `SIGINT`, `SIGTERM`,
`SIGHUP`, `SIGQUIT`, `SIGUSR1` and `SIGUSR2` on to the command, and gives the
slots back however the command ends. While `pool run` is in a terminal's
foreground it does not pass `SIGINT`, `SIGQUIT` or `SIGHUP` on, because the
terminal sends them to the command itself; one sent to `pool run` alone with
`kill` is then lost, so send `SIGTERM`. Ctrl-C while it waits leaves the line. It starts a daemon when none
serves the database.

The exit status is the command's, or `128` plus the number of the signal that
ended it. `125` means Centurion could not get the slots (no daemon, no such
pool, more slots than it has) and the command was **not run**. `126` and `127`
mean the command could not be executed or was not found. Wrong options exit
`2`.

If the daemon goes away while the command runs, the command goes on to its end
and `pool run` prints a warning at once. A stopping daemon still counts the slot
until its lease ends, up to 30 seconds; after that other work of the pool may run
beside the command.

## A holder's own commands do not wait

A command run by a step that holds slots, or by a `pool run`, would wait for
ever if it asked for the same slot again. It doesn't: the holder names a
**lease** in `CENTURION_POOL_LEASE`, a file under
`<database>.leases/` that the holder keeps locked while it holds the slots. A
`pool run` that finds a locked lease of its pool and database runs its command
at once on the holder's slots, also when it asks for more than the holder has
(it says so). Commands run side by side under one holder share its slots.

A lease taken inside another names it, so the slots of every holder above are
found (up to 32), each only while it is kept. A lease counts only while its
holder keeps it. A process that outlives the step that started it, or a copy of
its environment used later, waits its turn like any other. A copy used while the
holder still holds the slots counts as inside it.

Where `<database>.leases/` cannot be written, as in a sandbox that reaches only
the daemon's socket, the lease is in `centurion-pool-leases-<uid>/` under
`$TMPDIR` (else `/tmp`), a directory only its user can use. Where neither can be
written the command runs all the same, without a lease: a `pool run` of the same
pool inside it then waits for its own holder and never ends.

A step also gets `CENTURION_POOL_DATABASE`, the database of the daemon that
runs it, because its `HOME` is its own directory. `pool` commands use it when
no `--database`, `CENTURION_DATABASE` or `CENTURION_HOME` names one, and then
start no daemon.

A vendor's sandbox can stand in the way of a command an agent runs itself:
Claude Code's sandbox refuses the daemon's socket and Codex's permission
profile may not allow running `centurion`. In a step that states `uses`, the
step already holds the slot, so its commands need no `pool run`.

## See who holds and who waits

```sh
centurion pool list
centurion pool list --json
```

Each pool with its capacity, who holds its slots and who waits, and since when.
A step is named by its run and activity, and a `pool run` by its command line,
shortened. For a shell or another interpreter given its command as a string only
the program and the option are shown (`sh -c …`). When anything else looks like
a secret or could announce one, only the program's name is shown, followed by
`…`, and a short option with a value attached that is not plainly harmless is
shown as `…`. No such check catches everything: don't put secrets on a command
line. `run watch` says when a step of the run waits for
a slot.

## Limits

- **Do not wrap a command that waits for a run in `pool run`** when steps of the
  run use the same pool, such as `pool run -- centurion run start NAME --wait`.
  The step may wait for the slot the wrapper holds. When no other slot can serve
  it, it waits for ever: waiting does not count towards the run's time limits, so
  neither ends. A run does not borrow the slot of the command that started it.
  `run start`, `script run` and `delivery start` with `--wait` warn when they see
  this; `run watch` and other programs do not.
- A command that deletes its holder's lease directory (`<database>.leases/`, or
  `centurion-pool-leases-<uid>/` under `$TMPDIR`) and then calls `pool run` waits
  for its own holder.
- `pool run` killed with `SIGKILL` gives its slots back while the command it
  started may still run.
- While a command runs work in its own process (`--daemon never`, or a start
  with `--local --wait`), no daemon can start, so `pool run` elsewhere fails
  with `125`.
- `pool list` shows nothing for a database no daemon has served.
