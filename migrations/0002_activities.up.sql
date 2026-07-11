-- ============================================================
-- Logical durable activities
-- ============================================================

-- activities: one replay-addressable side-effect intent per run and command
-- key. Effect class, policies, input hash, retry state, and lease generation
-- are frozen here so recovery can decide safely after worker loss.
create table activities (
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
  command_key text not null check (length(command_key) > 0),
  activity_type text not null check (length(activity_type) > 0),
  effect_class text not null check (effect_class in (
    'pure', 'idempotent', 'reconcilable', 'at_most_once', 'unsafe'
  )),
  idempotency_key text,
  reconciliation_policy_json text not null check (json_valid(reconciliation_policy_json)),
  late_result_policy_json text not null check (json_valid(late_result_policy_json)),
  status text not null check (status in (
    'pending',
    'running',
    'waiting_retry',
    'waiting_user',
    'completed',
    'failed',
    'cancelled',
    'abandoned',
    'reconciliation_required'
  )),
  input_json text not null check (json_valid(input_json)),
  input_sha256 text not null check (
    length(input_sha256) = 64
    and input_sha256 = lower(input_sha256)
    and input_sha256 not glob '*[^0-9a-f]*'
  ),
  result_json text check (result_json is null or json_valid(result_json)),
  error_json text check (error_json is null or json_valid(error_json)),
  retry_policy_json text not null check (json_valid(retry_policy_json)),
  timeout_at integer,
  next_attempt_at integer,
  lease_owner text,
  lease_expires_at integer,
  heartbeat_at integer,
  lease_generation integer not null default 0 check (lease_generation >= 0),
  attempt_count integer not null default 0 check (attempt_count >= 0),
  created_at integer not null,
  started_at integer,
  completed_at integer,
  unique (run_id, command_key),
  check (
    status = 'running'
    or (lease_owner is null and lease_expires_at is null and heartbeat_at is null)
  ),
  check (
    status <> 'completed'
    or (result_json is not null and completed_at is not null)
  )
);

create index activities_ready_idx
on activities (status, next_attempt_at, created_at);

create index activities_expired_lease_idx
on activities (status, lease_expires_at)
where status = 'running';

create index activities_run_created_at_idx
on activities (run_id, created_at);

create trigger completed_activities_are_immutable
before update on activities
when old.status = 'completed'
begin
  select raise(abort, 'completed activities are immutable');
end;

-- ============================================================
-- Concrete activity attempts
-- ============================================================

-- activity_attempts: immutable outcome records for each fenced execution
-- attempt. Ordinal and lease-generation uniqueness prevent a stale worker from
-- being mistaken for the current owner after recovery.
create table activity_attempts (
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
  ordinal integer not null check (ordinal > 0),
  worker_id text not null check (length(worker_id) > 0),
  lease_generation integer not null check (lease_generation > 0),
  dispatch_state text not null check (dispatch_state in (
    'not_dispatched', 'dispatched', 'acknowledged', 'ambiguous'
  )),
  status text not null check (status in (
    'running', 'completed', 'failed', 'cancelled', 'abandoned'
  )),
  error_class text,
  error_message text,
  retry_after_at integer,
  started_at integer not null,
  heartbeat_at integer,
  completed_at integer,
  unique (activity_id, ordinal),
  unique (activity_id, lease_generation),
  check (
    status = 'running'
    or completed_at is not null
  )
);

create index activity_attempts_activity_started_at_idx
on activity_attempts (activity_id, started_at);

create trigger terminal_activity_attempts_are_immutable
before update on activity_attempts
when old.status <> 'running'
begin
  select raise(abort, 'terminal activity attempts are immutable');
end;
