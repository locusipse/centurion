# Why did an agent call fail?

This guide finds the cause of a failed or blocked agent call from what
Centurion records. Each step below narrows the search, and you should not
need to reproduce the call. Telemetry carries ids and names only. The
targets, inputs and output are in the effect log and the evidence files.

## Before the run

Start a local OpenTelemetry collector and Grafana, and export to them. Run
this way when you want to diagnose a model call.

```sh
# any stack that takes OTLP over HTTP on port 4318 and serves Grafana on port 3000
export OTEL_EXPORTER_OTLP_ENDPOINT=http://127.0.0.1:4318
```

Set the endpoint for `centuriond` and `centurion`. If you have Centurion
[Centurion Explorer](https://github.com/locusipse/centurion-explorer), a separate run viewer, set it for Explorer
too, and also set
`EXPLORER_TRACE_URL` to Grafana's trace view, such as
`http://127.0.0.1:3000/explore?...{trace_id}...`, so each step on the run
page links to its span.

## 1. The run page

This step needs Explorer; without it, start at step 2. Explorer's run page
gives each step a line. An agent call's line names its
outcome, and for a `blocked` call each refused tool and its target, such as
`blocked (denied: Write /tmp/x.txt)`. The **trace ↗** link opens the
call's span.

## 2. The logs

In Grafana, Explore the log records: every `agent tool denied` record
is one refusal. Each record has its run, attempt,
vendor and tool, and the trace and span ids of the call. To read the whole
call, query Loki for the run:

```logql
{service_name=~"centurion.*"} | component="centurion.agent" | run_id="<run id>"
```

`agent run started` is logged when the call's process is about to launch (a
call a resumed run answers from the earlier run logs `agent call reused` and
neither `agent run started` nor `agent run exited`; a call refused or cancelled
before it launches logs no `agent run started` either). It is followed by
`agent call processes ended` (how many processes the call left that were
`found`, `ended` and `left`, with `left_pids`, each process in `processes` and
those seen during the call and gone at the sweep in `gone`, and the
`leftover_marker` and `unread_marker` written), then one `agent tool denied` per refusal, with the
`layer` that refused it (`permission_rule` or `sandbox`; a refused Bash command
or a command Codex declined is one), then one `agent command failed` per command
the vendor reported as failed (see below), then
`agent run exited`, which gives the `outcome` and the counts `tool_uses` and
`tool_denials`, and how the process ended: `exit_code` (128 + N when signal N
ended it, so 137 is SIGKILL), `signal`, `ended_by` and `host_pid`, the pid of
the Centurion process that ran the call. `ended_by` is `host_stop` when this
host killed the process on a stop request (the run was cancelled, or the
process running the attempt was stopping), `host_deadline` on the call's
deadline, `host_output_limit` on its stdout bound, `signal` for a signal
from outside the host and `exit` for the vendor's own exit. A capability
that fails without a result logs `agent run failed` with its `code` (also as
`error_code`) instead. `agent run exited` also carries what the call used and
cost: `gen_ai.usage.input_tokens`, `gen_ai.usage.output_tokens`,
`gen_ai.usage.cache_read.input_tokens` and `gen_ai.usage.cache_creation.input_tokens`,
`cost_usd`, `billing`, `num_turns`, `implementation` and `vendor_session_id`.
A call refused before it launched logs `agent admission refused` (a warning)
with `refusal`, the name of what was refused (`vendor`, `model`, `effort`,
`tools`, `budget`, `deadline`, `commands`, `run_tokens`, `isolated_worktrees`,
`read_dirs` or `other`) and never the reason's text; for `run_tokens` it also
has `run_tokens_used` and `run_tokens_limit`. The counter
`centurion.agent.admission_refusals` counts them by vendor and refusal. A
model turn has its own records, `model turn started` and `model turn exited`
(or `model turn failed`), in the component `centurion.model`.

In a resumed run `agent run exited` also has `resume_miss`, the reason the
earlier run did not answer this call. A command the operating system's sandbox
stopped inside an allowed call has no `agent tool denied` record: it is no
refusal. A command that exits with a failure, such as a silent exit 1 from
`launchctl submit` under Claude's sandbox, logs `agent command failed` (info)
with `index`, the command's place in the call's commands, its `exit_code` when
the vendor gave one, the `sandbox` the call ran under and `layer=unknown`. The
host reads the vendor's result and not the system's sandbox log, so it cannot
say which layer stopped the command, or whether any did: a command can fail for
its own reasons. The command's text is never logged: read it from the call's
result, as the command at that `index`. The counter
`centurion.agent.command_failures` counts them by vendor and sandbox, and the
span has `commands_failed`. A call answered from an earlier run logs none.

A call ended by `host_stop` in a run nobody cancelled was run by another
process that stopped: every process that runs a database's work claims any
run's calls. One process runs a database's work at a time: `centuriond`,
or an in-process start that waits (`run start`, `script run` or `delivery
start` with `--wait` and `--local`), which is refused with `conflict` while
another holds `<database>.centuriond.lock`; the file names the holder's pid.

## 3. The span

The call's `centurion.capability` span has `run_id`, `attempt_id` and
`position`, and for an agent call the same `exit_code`, `signal`, `ended_by`
and `host_pid` as its log record, and in a resumed run `reused` (true, with
`reuse_source_run`, for a call answered from the earlier run; false, with
`resume_miss`, for one that ran live after a miss). The span also has the call's usage under the GenAI names (`gen_ai.usage.*`),
`cost_usd`, `billing`, `num_turns`, `implementation` and `vendor_session_id`;
for an agent call, which sandbox applied (`sandbox` is `claude_sandbox`,
`codex_profile` or `none`), how many of its commands failed (`commands_failed`, when
any did), whether its commands could reach the network
(`network`), how many directories the grant let it read (`read_dirs`) and its
commands were denied (`deny_read`) and the grant's workflow (`grant`); and
`error_code` when the call failed. It is a child of the attempt's span, so the
trace shows the attempt, its call and the effect in one tree. A snapshot's
span has `files_changed` and `bytes_changed`, and each commit of a worktree's
state is the span `centurion.state_store.commit`, whose `sandbox` is
`seatbelt_git`, the profile the host's own git ran under. `centurion.sandbox.calls`
counts calls by vendor and sandbox, `centurion.worktrees` counts the isolated
worktrees of calls, counted when the call ends, as `created`, `removed` and
`kept`, and `centurion.exec.failures` counts every failed `process.exec` by activity type and `reason` (`exit`, `signal` or
`timeout`; `centurion.check.failures` stays for checks). Together these name one row of the effect log. The span id is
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
- `exit_code`: how the vendor's process ended, 128 + N when signal N ended
  it. With `cancelled` or `timed_out` it is the host's SIGKILL (137); with
  `nonzero_exit` and 137, something outside the host killed it.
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
it timed out:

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
observability, in the pull request or issue the run informs, and raise it
as an issue on this repository.
