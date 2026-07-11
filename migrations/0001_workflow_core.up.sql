-- ============================================================
-- Immutable workflow definitions
-- ============================================================

-- workflow_definitions: frozen source, compatibility versions, capabilities,
-- and policy defaults used to replay a workflow under its original contract.
create table workflow_definitions (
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
  name text not null check (length(name) > 0),
  version integer not null check (version > 0),
  source text not null check (length(source) > 0),
  source_sha256 text not null check (
    length(source_sha256) = 64
    and source_sha256 = lower(source_sha256)
    and lower(source_sha256) not glob '*[^0-9a-f]*'
  ),
  lua_version text not null check (length(lua_version) > 0),
  engine_version text not null check (length(engine_version) > 0),
  capabilities_json text not null default '{}' check (json_valid(capabilities_json)),
  default_policy_json text not null default '{}' check (json_valid(default_policy_json)),
  origin text not null check (origin in ('builtin', 'file', 'generated', 'imported')),
  created_by_session_id text,
  created_at integer not null,
  unique (name, version)
);

create trigger workflow_definitions_are_not_updated
before update on workflow_definitions
begin
  select raise(abort, 'workflow definitions are immutable');
end;

create trigger workflow_definitions_are_not_deleted
before delete on workflow_definitions
begin
  select raise(abort, 'workflow definitions are immutable');
end;

-- ============================================================
-- Durable workflow runs
-- ============================================================

-- workflow_runs: current durable projection for one execution generation.
-- History, parentage, continuation lineage, and replay counters remain explicit
-- so restart recovery never depends on an in-memory Lua or C++ coroutine.
create table workflow_runs (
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
  definition_id text not null references workflow_definitions (id) on delete restrict,
  parent_run_id text references workflow_runs (id) on delete restrict,
  root_run_id text not null references workflow_runs (id) on delete restrict,
  continued_from_run_id text references workflow_runs (id) on delete restrict,
  history_generation integer not null default 0 check (history_generation >= 0),
  parent_command_key text,
  status text not null check (status in (
    'pending',
    'runnable',
    'running',
    'waiting_activity',
    'waiting_retry',
    'waiting_user',
    'paused',
    'suspended',
    'completed',
    'failed',
    'cancelled',
    'nondeterministic'
  )),
  input_json text not null check (json_valid(input_json)),
  result_json text check (result_json is null or json_valid(result_json)),
  error_json text check (error_json is null or json_valid(error_json)),
  policy_snapshot_json text not null check (json_valid(policy_snapshot_json)),
  budget_snapshot_json text not null check (json_valid(budget_snapshot_json)),
  auto_resume integer not null check (auto_resume in (0, 1)),
  replay_count integer not null default 0 check (replay_count >= 0),
  resume_count integer not null default 0 check (resume_count >= 0),
  last_event_sequence integer not null default 0 check (last_event_sequence >= 0),
  started_at integer,
  suspended_at integer,
  completed_at integer,
  created_at integer not null,
  updated_at integer not null,
  check (parent_run_id is null or parent_run_id <> id),
  check (continued_from_run_id is null or continued_from_run_id <> id)
);

create index workflow_runs_status_updated_at_idx
on workflow_runs (status, updated_at);

create index workflow_runs_root_created_at_idx
on workflow_runs (root_run_id, created_at);

create index workflow_runs_parent_created_at_idx
on workflow_runs (parent_run_id, created_at);

-- ============================================================
-- Append-only workflow history
-- ============================================================

-- workflow_events: authoritative ordered history for deterministic replay.
-- The sequence triggers reject gaps and advance the run projection in the same
-- transaction; update/delete triggers make committed history immutable.
create table workflow_events (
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
  run_id text not null references workflow_runs (id) on delete restrict,
  sequence integer not null check (sequence > 0),
  event_type text not null check (length(event_type) > 0),
  command_key text,
  activity_id text,
  causation_event_id text references workflow_events (id) on delete restrict,
  correlation_id text not null check (
    length(correlation_id) = 36
    and correlation_id = lower(correlation_id)
    and substr(correlation_id, 9, 1) = '-'
    and substr(correlation_id, 14, 1) = '-'
    and substr(correlation_id, 15, 1) = '7'
    and substr(correlation_id, 19, 1) = '-'
    and substr(correlation_id, 20, 1) glob '[89ab]'
    and substr(correlation_id, 24, 1) = '-'
    and length(replace(correlation_id, '-', '')) = 32
    and replace(correlation_id, '-', '') not glob '*[^0-9a-f]*'
  ),
  payload_json text not null check (json_valid(payload_json)),
  created_at integer not null,
  unique (run_id, sequence)
);

create index workflow_events_run_created_at_idx
on workflow_events (run_id, created_at);

create trigger workflow_events_require_next_sequence
before insert on workflow_events
for each row
when
  new.sequence <> (
    select workflow_runs.last_event_sequence + 1
    from workflow_runs
    where workflow_runs.id = new.run_id
  )
begin
  select raise(abort, 'workflow event sequence is not next');
end;

create trigger workflow_events_advance_run_sequence
after insert on workflow_events
for each row
begin
  update workflow_runs
  set last_event_sequence = new.sequence
  where id = new.run_id;
end;

create trigger workflow_events_are_not_updated
before update on workflow_events
begin
  select raise(abort, 'workflow events are append-only');
end;

create trigger workflow_events_are_not_deleted
before delete on workflow_events
begin
  select raise(abort, 'workflow events are append-only');
end;
