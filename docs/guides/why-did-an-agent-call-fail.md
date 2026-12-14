# Why did an agent call fail?

This guide finds the cause of a failed or blocked agent call from what
Centurion records. Each step below narrows the search, and you should not
need to reproduce the call. Telemetry carries ids and names only. The
targets, inputs and output are in the effect log and the evidence files
([ADR-0105](https://github.com/locusipse/products/blob/main/centurion/adrs/0105-centurions-telemetry.md)
section 4,
[ADR-0120](https://github.com/locusipse/products/blob/a227e7dd299747b873449e2d4c887530864314b8/centurion/adrs/0120-an-agent-call-is-diagnosable-from-its-logs-and-trace.md)).

## Before the run

Start the local stack and export to it. A verification run that calls a
model always runs this way
([verification strategy](https://github.com/locusipse/products/blob/main/centurion/verification/strategy.md#model-calling-runs-and-their-gate)).

```sh
make -C ../infrastructure telemetry-up          # Grafana on http://127.0.0.1:3000
export OTEL_EXPORTER_OTLP_ENDPOINT=http://127.0.0.1:4318
```

Set the endpoint for `centuriond`, for `centurion` and for Explorer. Also set
`EXPLORER_TRACE_URL` to Grafana's trace view, such as
`http://127.0.0.1:3000/explore?...{trace_id}...`, so each step on the run
page links to its span.

## 1. The run page

Explorer's run page gives each step a line. An agent call's line names its
outcome, and for a `blocked` call each refused tool and its target, such as
`blocked (denied: Write /tmp/x.txt)`. The **trace ↗** link opens the
call's span.

## 2. The logs

In Grafana, the *Centurion operations* dashboard's *Refused tool uses* panel
lists every `agent tool denied` record. Each record has its run, attempt,
vendor and tool, and the trace and span ids of the call. To read the whole
call, query Loki for the run:

```logql
{service_name=~"centurion.*"} | component="centurion.agent" | run_id="<run id>"
```

`agent run started` is followed by one `agent tool denied` per refusal, then
`agent run exited`, which gives the `outcome` and the counts `tool_uses` and
`tool_denials`. A capability that fails without a result logs `agent run
failed` with its `code` instead.

## 3. The span

The call's `centurion.capability` span has `run_id`, `attempt_id` and
`position`. Together these name one row of the effect log. The span id is
derived from the same three values, so a link from Explorer and a record in
Loki lead to the same call.

## 4. The effect row

```sh
centurion run effects <run id> --activity <activity id> --json | jq '.[] | select(.capability == "agent.run") | .output'
```

The run is the call's own run, often a child of the root: take its id from
the span's `run_id` or from the run page, since `centurion run list` lists
root runs only. Without `--json` the command prints text that `jq` cannot
read.

The result names what the logs only count:

- `permission_denials`: each refused tool and its `target` (a file tool's
  path, or a search's pattern and path, cut at 512 bytes).
- `tools`: each tool use other than Bash in order, with its target and
  `ran`, `failed` or `denied`.
- `commands`: each Bash command, with its exit code or `denied`.
- `workspace.path`: the call's worktree. A refused target outside it means
  the agent wrote where its permissions do not reach.
- `stream`: the evidence file holding Claude's whole event stream, kept for
  every version 2 Claude call.

## 5. The stream

The file named by `stream` (mode 0600) holds every message, tool input and
tool output of the call. Open it only when the effect row is not enough, and
treat it as you treat the worktree:

```sh
jq -c 'select(.type == "assistant") | .message.content[] | select(.type == "tool_use") | {name, input}' <stream file>
```

## A failed check

A check that fails is a completed activity: the command ran, and its exit
status says it failed. The logs name it with `check failed`, a warning
with the run, attempt and position, the exit status or signal, and whether
it timed out
([ADR-0121](https://github.com/locusipse/products/blob/4e556de47a3598c402463b3e1310aff2380bf08c/centurion/adrs/0121-a-failed-check-is-in-the-logs-and-the-trace.md)):

```logql
{service_name=~"centurion.*"} | component="centurion.check" | detected_level="warn"
```

The call's `process.exec` span, with `activity_type=centurion.check@1`,
carries the same values. Its run, attempt and position name the effect row,
whose `input` has the command and whose `output` has its `stdout` and
`stderr`:

```sh
centurion run effects <run id> --activity <activity id> --json | jq '.[] | select(.position == <position>) | .output'
```

The check's name, command and output are only in the effect row.

## When this was not enough

If you could not find the cause from these five steps, and needed a
reproduction, a transcript or a guess, record it as a gap in Centurion's
observability, in the pull request or ADR the run informs, and raise it as a
change.
