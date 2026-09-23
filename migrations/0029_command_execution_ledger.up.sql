-- Durable record of every supervised command, and the per-workspace lease that
-- serializes them (plan 1047 tasks 6583/5805; ADR-0058 fixes the supervisor
-- these rows describe).
--
-- Two tables, for two different questions. `command_executions` answers "what
-- did this host run, under whose policy, and how did it end" long after the
-- process is gone. `workspace_execution_leases` answers "is a workspace busy
-- right now", which is a question about the present and has exactly one row
-- per workspace by construction.
--
-- NO PROCESS-IDENTITY COLUMNS here. Whether an effect provably started, and
-- the process claim that proves it, live in `activity_effect_records`
-- (ADR-0045/0046): duplicating pid or start-token into this ledger would
-- create a second answer to a question that one already owns, and recovery
-- would have to decide which to believe.
create table command_executions (
  id text primary key not null check (
    length(id) = 36
    and id = lower(id)
    and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-'
    and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-'
    and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-'
    and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  activity_id text not null references activities (id) on delete restrict,
  attempt_id text not null references activity_attempts (id) on delete restrict,
  workspace_id text references workspaces (id) on delete restrict,
  -- What KIND of child this was. The ceilings and the network posture differ
  -- per kind (tasks 6585/6586), and a stored kind is what lets a later
  -- decision apply to one and not the other without re-deriving it from the
  -- policy entry.
  kind text not null check (kind in ('command', 'provider_agent')),
  -- Policy lineage. The digest is the frozen policy entry this command was
  -- admitted under, so an audit can prove what the rules WERE at the time
  -- rather than what they are now. There is no foreign key yet because
  -- `command_policies` arrives with task 5793; the digest is meaningful on its
  -- own and the reference is added when that table exists.
  policy_entry_name text not null check (length(policy_entry_name) between 1 and 256),
  policy_digest text not null check (
    length(policy_digest) = 64
    and policy_digest = lower(policy_digest)
    and policy_digest not glob '*[^0-9a-f]*'
  ),
  -- The executable and a digest of the canonical argument vector, never the
  -- arguments themselves: a tail can carry a secret, and task 5808 redacts it
  -- at the telemetry surface for the same reason it is absent here.
  executable_path text not null check (length(executable_path) between 1 and 4096),
  argument_digest text not null check (
    length(argument_digest) = 64
    and argument_digest = lower(argument_digest)
    and argument_digest not glob '*[^0-9a-f]*'
  ),
  -- The intent record this execution was admitted under. It names an
  -- `activity_effect_records` row by its attempt-scoped operation key, which
  -- is what makes "the command provably never started" answerable.
  intent_operation_key text not null check (length(intent_operation_key) between 1 and 512),
  -- How it ended, as a constrained column rather than a convention inside
  -- JSON, so reconciliation can classify without parsing.
  --
  -- `workspace_busy` is terminal and non-repairable on purpose (task 5805): a
  -- command that could not take the lease never ran, and queueing it would
  -- turn a bounded wait into an unbounded one.
  -- NULL while the command is still running. A running row must exist before
  -- its outcome does — the lease references it — and giving it a placeholder
  -- class would make an execution interrupted by a crash, and never finished,
  -- read as an ending somebody observed. The pairing with `completed_at` below
  -- is what keeps "no class yet" from being mistaken for "no class ever".
  terminal_class text check (terminal_class is null or terminal_class in (
    'completed', 'failed', 'timed_out', 'spawn_failed', 'workspace_busy', 'cancelled'
  )),
  exit_status integer check (exit_status is null or exit_status between -1 and 255),
  termination_signal integer check (termination_signal is null or termination_signal >= 0),
  -- Staged transcript, when one was captured. Nullable because a refused
  -- command has no output at all, which is different from empty output.
  transcript_artifact_id text references artifacts (id) on delete set null,
  usage_json text check (usage_json is null or json_valid(usage_json)),
  -- Epoch milliseconds, as everywhere else in this schema. No duration column:
  -- it is these two subtracted, and a stored copy is a second answer that can
  -- disagree with the first.
  started_at integer not null,
  completed_at integer check (completed_at is null or completed_at >= started_at),
  -- An execution is running or it is over, and the two states are told apart
  -- by `completed_at` alone. A row that carries an outcome without a
  -- completion time, or a completion time without an outcome, is neither.
  check ((terminal_class is null) = (completed_at is null)),
  -- A command that ended without running has no exit status and no signal;
  -- one that ran has exactly one of the two; one still running has neither
  -- yet. Encoded here so the columns cannot drift into a combination no
  -- reader knows how to interpret.
  check (
    case
      when terminal_class is null
        then exit_status is null and termination_signal is null
      when terminal_class in ('spawn_failed', 'workspace_busy')
        then exit_status is null and termination_signal is null
      else (exit_status is null) <> (termination_signal is null)
    end
  )
);

create index command_executions_activity on command_executions (activity_id, started_at);

create index command_executions_workspace on command_executions (workspace_id, started_at);

-- Exclusive execution per workspace. The primary key IS the exclusivity: one
-- row per workspace, so a second command cannot hold a lease the first has,
-- and no counter or advisory convention can drift out of agreement with it.
create table workspace_execution_leases (
  workspace_id text primary key not null references workspaces (id) on delete restrict,
  execution_id text not null references command_executions (id) on delete restrict,
  -- The attempt that owns this lease. A daemon that dies holding one is
  -- resolved through the `opaque_effect` reconciliation path keyed on this
  -- owner (task 5805) rather than by guessing from a timeout, which cannot
  -- distinguish a crashed holder from a slow command.
  --
  -- Deliberately NOT a reference to `tool_calls`: that table admits exactly
  -- one `tool_name` (`workspace.read_file.v1`, migration 0011), so a lease
  -- taken for a command could never name a row in it. The attempt is the real
  -- owner and is fenced by lease generation already.
  owning_attempt_id text not null references activity_attempts (id) on delete restrict,
  acquired_at integer not null,
  -- Advisory only: it bounds how long a reader waits before reporting
  -- `workspace_busy`, and never authorizes stealing the lease. Expiry is not
  -- evidence that the holder is gone.
  expires_at integer not null check (expires_at >= acquired_at)
);

create index workspace_execution_leases_execution on workspace_execution_leases (execution_id);
