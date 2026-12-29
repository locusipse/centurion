# The run contract

What another program may rely on to start a run, read it by its id, follow it
and answer its gates, over the daemon's socket. The program never opens
Centurion's database or store.

The framing, handshake, message types and error object are the engine's
[daemon protocol](https://github.com/locusipse/centurion-engine/blob/main/docs/protocol.md),
protocol 1. `src/daemon/run_contract.t.cpp` pins the fields and error codes
below.

## Reaching the daemon

The database is the one the program is given, else `$CENTURION_DATABASE`, else
`[daemon] database` in `config.toml` under `$CENTURION_HOME` (default
`~/.centurion`), else `<home>/data/centurion.db`. The socket is
`<database>.sock`, owner only.

When nothing accepts on the socket, start the daemon detached, in its own
session, with standard input from `/dev/null` and output appended to
`<database>.serve.log`:

```
centuriond --database <database> serve --idle-exit 5m
```

and connect again until it answers, as the engine protocol's "Starting a daemon
on demand" says. Racing starts are safe. A daemon started this way retires when
idle; `daemon.hold` keeps it up while a person is looking.

Check that `welcome.ops` has `centurion.run.get` and
`centurion.gate.answer` before relying on them.

## Who the caller is

The `scope` in `hello` is the principal. A run belongs to the principal that
started it, and nothing of it is visible to another, except to a delegate.

| Connection | Scope | May answer |
|---|---|---|
| The person's own terminal | `local`, or the person's principal | questions and approvals |
| A conversation: a tool server, an agent or anything acting for the person | a delegated actor's principal | questions only |

A delegated actor is set up once by the person:

```sh
centurion actor add person chat --for-principal chat --acts-for local
centurion actor grant chat question.answer
```

It holds no action but `question.answer`. It reads the person's runs with
`centurion.run.get` and answers their questions. An approval is refused
whatever it sends. The engine's `run.get`, `run.list` and `run.follow` show a
delegate only the runs its own scope started, so it follows a person's run by
asking `centurion.run.get` again.

A conversation that starts runs for the person starts them on a connection with
the person's scope, and answers on its delegate connection.

Such a conversation server holds a connection with the person's scope, so it is
trusted not to approve with it: the daemon cannot tell that connection from the
person. Keep the server's own code, not the model it serves, in charge of which
connection a request goes to.

The daemon admits only peers with its own uid and takes the scope as sent. The
delegate rule binds a program that connects with the delegate's scope. A
program that connects with the person's scope, or that opens the database
itself, is the person: keeping an agent away from both is the job of whatever
runs the agent.

## Starting

`run.start_bundle`, as the engine protocol says, with the installed bundle's
name in `bundle`, its `input` and a `request_key`:

```json
{"bundle":"acme/extract","input":{},"request_key":"<1 to 128 bytes>"}
```

The run's id is `run.id` in the reply. A workflow of a
[workflow folder](guides/workflow-folders.md) is installed by
`centurion workflow install` (or by `centurion run start` of its prefixed name)
first; the socket starts installed bundles only.

A bundle that needs a folder or program which is not
[listed on the machine](guides/grants.md) starts in `waiting_user` with no step
taken, and one approval gate: `key` `start.grants`, `name` `grants`, `prompt`
the text to show a person in full.

## Reading a run: `centurion.run.get`

A read. Args: `{"run_id": "<id>"}`, nothing else.

```json
{"format":"centurion.run.v1",
 "run_id":"…","root_run_id":"…","parent_run_id":null,
 "status":"waiting_user","ended":false,"last_event_sequence":12,
 "step":{"key":"phase-0.gate-1","event":"interaction.requested"},
 "turns":[{"run_id":"…","vendor":"claude","model":"…","output_tokens":120,
           "started_at_ms":0,"last_event_at_ms":0}],
 "result":null,"error":null,
 "runs":[{"run_id":"…","parent_run_id":null,"status":"waiting_user","last_event_sequence":12}],
 "gates":[{"interaction_id":"…","run_id":"…","key":"phase-0.gate-1","name":"colour",
           "kind":"question","prompt":"Which colour?","send":"answer",
           "choices":["red","blue"],"publishes":false,"may_answer":true,"opened_at_ms":0}]}
```

| Field | Meaning |
|---|---|
| `status` | the engine's run status: `pending`, `runnable`, `running`, `waiting_activity`, `waiting_retry`, `waiting_user`, `waiting_children`, `waiting_timer`, `waiting_signal`, `paused`, `suspended`, `completed`, `failed`, `cancelled`, `nondeterministic` |
| `ended` | the run is `completed`, `failed`, `cancelled` or `nondeterministic` and will change no more |
| `step` | the key of the run's latest event that names one, and that event's type; null before the first. A workflow's keys are its own and may change with its version |
| `turns` | the model turns running now in this run and its children. It is the only progress there is: no share of the work done is known |
| `result`, `error` | the run's outputs or its failure, only once `ended`; else null. A workflow that ends with `wf.finish(value)` has `result.result = value` |
| `runs` | this run first, then its child runs, at any depth |
| `gates` | the pending gates of this run and its children, oldest first |
| `gates[].interaction_id` | this asking. Answer with it |
| `gates[].kind` | `question` (asks for information) or `approval` (asks for authority) |
| `gates[].send` | the answer's arg: `answer` for a question, `decision` for an approval |
| `gates[].choices` | what may be sent: `approve`, `reject` for an approval; a question's words, or `[]` for free text of 1 to 8192 bytes |
| `gates[].publishes` | approving it publishes a branch, which also takes the action `publish` |
| `gates[].may_answer` | whether this caller's grants allow answering it |

A run the caller does not own (or, for a delegate, the person it acts for does
not own) and a run that does not exist are both `not_found`.

The reply is not one transaction. The run is read first, so following from its
`last_event_sequence` misses nothing; a gate or a status may already reflect an
event after it.

## Following

The engine's `run.follow`, for each run in `runs`:

```json
{"run_id":"…","after_sequence":12,"until_settled":false}
```

Events arrive in `sequence` order, without gaps. Keep the last sequence
received; after a lost connection or an `end`, follow again with it as
`after_sequence` and nothing is missed or repeated. `end` carries the same
number as `cursor`. An event of type `interaction.requested` means a gate may
be pending and `children.requested` that there are runs to add: read
`centurion.run.get` again. A model turn's progress writes no event.

## Answering: `centurion.gate.answer`

```json
{"target":"<interaction_id>","answer":"blue","request_key":"<1 to 128 bytes>"}
{"target":"<interaction_id>","decision":"approve","reason":"…","request_key":"…"}
```

`target` is the gate's `interaction_id`, so the answer can only reach that
asking. (A run id is also accepted and answers whatever gate is pending there:
a program should not send it.) `gate` (the gate's name) is an optional check.
`decision` is `approve` or `reject`; `answer` is one of the choices, or the
free text. `reason` is optional, at most 8192 bytes, and not taken with free
text.

```json
{"id":"<interaction_id>","run_id":"…","gate":"colour","kind":"question",
 "answer_id":"…","decision":"answer","outcome":"answered","resolved":false,
 "released":true,"actor":{"kind":"person","name":"chat"},"grant":"question.answer"}
```

`outcome` is `answered`, or `replayed` for the same request again. `decision` is
`approve` or `reject` for an approval and `answer` for a question. `resolved`
says `target` was a run id. The store records the actor, the principal, the
connection's route (`daemon`, `local` or `workflow`) and the grant.

**A lost reply** is retried with the same args and the same `request_key`: the
answer is given once and the reply says `replayed`. In that reply `gate` is null.

### Errors

A client acts on `code` and `details.reason`; `message` is for a person.

| `code` | `details.reason` | When |
|---|---|---|
| `conflict` | `already_answered` | a second answer to this asking |
| `conflict` | `run_ended` | the run ended without this gate being answered |
| `conflict` | `record_conflict` | the `request_key` was used for something else: another answer, another gate or another operation |
| `invalid` | `not_granted` | the caller's actor lacks the action |
| `invalid` | `approval_needs_person` | a delegated actor sent anything to an approval gate |
| `invalid` | `wrong_kind` | `decision` to a question, or `answer` to an approval |
| `invalid` | `not_a_choice` | not one of the question's choices |
| `invalid` | `decision` | `decision` is not `approve` or `reject` |
| `unavailable` | `list_not_written` | an approval of `start.grants` could not be written to the list; the gate stays open |
| `conflict` | `question_stale` | what the run needs is no longer what the question named; reject it and start again |
| `conflict`, `invalid` | `still_held` | the run was not admitted; it has not ended and the gate stays open |
| `invalid` | `not_a_gate` | the interaction is not a gate |
| `invalid` | `gate_name` | `gate` names another gate |
| `invalid` | `no_pending_gate` | `target` is a run id and no gate is pending there |
| `invalid` | `ambiguous_gate` | `target` is a run id and more than one gate is pending there |
| `not_found` | `actor_not_found` | no actor maps from the caller's principal |
| `unsupported` | | `interaction.answer` and `run.signal`, which the daemon does not serve |

A malformed request is `invalid`, and `unavailable` means try again.

An approval of `start.grants` answers with fewer fields: `id`, `run_id`,
`outcome`, `replayed` and `released`.

## What may change

Within protocol 1 and `centurion.run.v1`, without breaking a client:

- a reply, an event or a gate gains a field;
- `status`, `kind`, `details.reason` or an event type gains a value: treat an
  unknown status as not ended (`ended` says), an unknown gate kind as an
  approval, and an unknown reason by its `code`;
- a new operation appears in `welcome.ops`.

A field removed or renamed, a value whose meaning changes, or a new required
arg takes a new `format` or a new operation.
