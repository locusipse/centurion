# Watch a run

## Watch a local run

Start the daemon with `centurion --database ./workflows.db serve`. Open a second
terminal and run `centurion --database ./workflows.db run watch RUN_ID` with
the identifier printed when the run started. The view shows the latest twelve
events, pending approvals, worker waits and the recorded outcome. A finished
agent call's line also names its key and its vendor, as in
`activity.completed   phase-2.agent-2   vendor codex`. Ctrl-C leaves
the workflow running. Redirect output to keep every event in a plain transcript.
Point [Explorer](https://github.com/locusipse/centurion-explorer/blob/main/docs/guides/run-locally.md)
at the same database socket and scope to open the same run in a browser.

## Watch a live terminal

Pass `--live-terminals` to the experimental `centurion colours claude-print`
command to create `terminals.sock` in that run's evidence directory. In a
second terminal, list the active attempts and attach to a session ID from
the list.

```sh
centurion terminal list /absolute/evidence/terminals.sock
centurion terminal attach /absolute/evidence/terminals.sock SESSION_ID
```

Ctrl-C closes the viewer. The Claude print profile withholds screen content.
The viewer can show permitted frames for a profile that publishes them.
The socket serves that one private runtime and closes when the run ends.

To list terminals across runs, place their evidence directories under one
absolute directory you own. Set `CENTURION_TERMINALS_DIR` to that parent,
then use `centurion terminal list` and `centurion terminal attach SESSION_ID`.
You can also pass the parent in place of the socket path. Discovery checks
only immediate private run directories and skips unavailable sockets.

To open that same run in Explorer while it is active, start Explorer with
`EXPLORER_SOCKET=/absolute/evidence/run.sock`,
`EXPLORER_SCOPE=centurion.session`, and
`EXPLORER_TERMINAL_SOCKET=/absolute/evidence/terminals.sock`. Use a short
absolute evidence path to fit both Unix socket paths. The query socket is
read-only and closes at the end of the invocation. The database remains
in the evidence directory. After the invocation ends, run
`centurion colours inspect /absolute/evidence` to serve its retained history
on the same `run.sock` without resuming workflows. Keep Explorer on that
socket and scope, and set `EXPLORER_RECORDINGS_DIR=/absolute/evidence` to
inspect the attempt's recording or artifact.

