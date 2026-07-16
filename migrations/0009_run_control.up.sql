-- Durable operator intent remains separate from the execution projection.
alter table workflow_runs add column control_intent text
check (control_intent is null or control_intent in ('pause', 'cancel'));

alter table workflow_runs add column control_generation integer not null default 0
check (control_generation >= 0);

alter table workflow_runs add column control_origin_run_id text
references workflow_runs (id) on delete restrict;

alter table workflow_runs add column control_requested_at integer;

-- Preserve legacy terminal and paused projections by assigning their first
-- explicit control lineage before the cross-column constraint is installed.
update workflow_runs
set
  control_intent = 'pause',
  control_generation = 1,
  control_origin_run_id = id,
  control_requested_at = updated_at
where status = 'paused';

update workflow_runs
set
  control_intent = 'cancel',
  control_generation = 1,
  control_origin_run_id = id,
  control_requested_at = coalesce(completed_at, updated_at)
where status = 'cancelled';

-- This final column owns the cross-column invariant so downgrade can remove it
-- before removing any referenced control field.
alter table workflow_runs add column cancellation_generation integer not null default 0
check ((
  cancellation_generation >= 0
  and (
    (
      control_intent is null
      and control_origin_run_id is null
      and control_requested_at is null
      and status <> 'paused'
      and status <> 'cancelled'
    )
    or (
      control_intent = 'pause'
      and control_origin_run_id is not null
      and control_requested_at is not null
      and status <> 'cancelled'
    )
    or (
      control_intent = 'cancel'
      and control_origin_run_id is not null
      and control_requested_at is not null
      and status = 'cancelled'
    )
  )
  and (status <> 'paused' or control_intent = 'pause')
  and (status <> 'cancelled' or control_intent = 'cancel')
  and (
    status not in ('completed', 'failed', 'nondeterministic')
    or control_intent is null
  )
) is true);

update workflow_runs
set cancellation_generation = 1
where status = 'cancelled';

alter table activities add column cancellation_generation integer not null default 0
check (cancellation_generation >= 0);

-- Migration 0002 freezes every completed activity before update. Temporarily
-- remove that trigger so legacy terminal rows can receive their additive
-- cancellation fence, then restore the exact invariant in this transaction.
drop trigger completed_activities_are_immutable;

update activities
set cancellation_generation = coalesce((
  select workflow_runs.cancellation_generation
  from workflow_runs
  where workflow_runs.id = activities.run_id
), 0);

create trigger completed_activities_are_immutable
before update on activities
when old.status = 'completed'
begin
  select raise(abort, 'completed activities are immutable');
end;

-- Exact first-delivery semantics survive later projection changes while the
-- principal-scoped rpc_requests row remains the idempotency authority.
create table run_control_outcomes (
  rpc_request_id integer primary key references rpc_requests (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  operation text not null check (operation in ('pause', 'resume', 'cancel')),
  definition_id text not null,
  parent_run_id text,
  root_run_id text not null,
  continued_from_run_id text,
  history_generation integer not null check (history_generation >= 0),
  parent_command_key text,
  run_status text not null check (run_status in (
    'pending', 'runnable', 'running', 'waiting_activity', 'waiting_retry',
    'waiting_user', 'paused', 'suspended', 'completed', 'failed', 'cancelled',
    'nondeterministic'
  )),
  input_json text not null,
  result_json text,
  error_json text,
  policy_snapshot_json text not null,
  budget_snapshot_json text not null,
  auto_resume integer not null check (auto_resume in (0, 1)),
  control_intent text check (control_intent is null or control_intent in ('pause', 'cancel')),
  control_generation integer not null check (control_generation >= 0),
  control_origin_run_id text references workflow_runs (id) on delete restrict,
  control_requested_at integer,
  cancellation_generation integer not null check (cancellation_generation >= 0),
  replay_count integer not null check (replay_count >= 0),
  resume_count integer not null check (resume_count >= 0),
  event_sequence integer not null check (event_sequence >= 0),
  started_at integer,
  suspended_at integer,
  completed_at integer,
  created_at integer not null,
  updated_at integer not null,
  achieved_state integer not null check (achieved_state in (0, 1)),
  quiesced integer not null check (quiesced in (0, 1)),
  check (
    (control_intent is null and control_origin_run_id is null and control_requested_at is null)
    or (
      control_intent is not null
      and control_origin_run_id is not null
      and control_requested_at is not null
    )
  )
);

create index workflow_runs_control_recovery_idx
on workflow_runs (control_intent, root_run_id, parent_run_id, id)
where control_intent is not null;

create index workflow_runs_owned_tree_idx
on workflow_runs (root_run_id, parent_run_id, id);

create index activities_run_control_idx
on activities (run_id, cancellation_generation, status, id);

create index run_control_outcomes_run_idx
on run_control_outcomes (run_id, rpc_request_id);
