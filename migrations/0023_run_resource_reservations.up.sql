-- Frozen per-root-run capacity and per-attempt accounting required by ADR-0043.
create table run_resource_budgets (
  run_id text primary key not null references workflow_runs (id) on delete restrict,
  policy_fingerprint text not null check (length(policy_fingerprint) > 0),
  legacy_unbounded integer not null check (legacy_unbounded in (0, 1)),
  input_bytes_ceiling integer check (input_bytes_ceiling is null or input_bytes_ceiling >= 0),
  result_bytes_ceiling integer check (result_bytes_ceiling is null or result_bytes_ceiling >= 0),
  evidence_bytes_ceiling integer check (evidence_bytes_ceiling is null or evidence_bytes_ceiling >= 0),
  activity_concurrency_ceiling integer check (activity_concurrency_ceiling is null or activity_concurrency_ceiling > 0),
  attempt_ceiling integer check (attempt_ceiling is null or attempt_ceiling > 0),
  run_deadline_at integer check (run_deadline_at is null or run_deadline_at > 0),
  input_bytes_used integer not null default 0 check (input_bytes_used >= 0),
  result_bytes_used integer not null default 0 check (result_bytes_used >= 0),
  evidence_bytes_used integer not null default 0 check (evidence_bytes_used >= 0),
  settled_attempts integer not null default 0 check (settled_attempts >= 0),
  check (
    (
      legacy_unbounded = 1 and input_bytes_ceiling is null and result_bytes_ceiling is null
      and evidence_bytes_ceiling is null and activity_concurrency_ceiling is null and attempt_ceiling is null
      and run_deadline_at is null
    )
    or legacy_unbounded = 0
  )
);

create table activity_attempt_resource_reservations (
  attempt_id text primary key not null references activity_attempts (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  input_bytes_reserved integer not null check (input_bytes_reserved >= 0),
  result_bytes_reserved integer not null check (result_bytes_reserved >= 0),
  evidence_bytes_reserved integer not null check (evidence_bytes_reserved >= 0),
  status text not null check (status in ('reserved', 'settled', 'uncertain')),
  input_bytes_used integer check (input_bytes_used is null or input_bytes_used >= 0),
  result_bytes_used integer check (result_bytes_used is null or result_bytes_used >= 0),
  evidence_bytes_used integer check (evidence_bytes_used is null or evidence_bytes_used >= 0),
  completion_evidence_json text check (completion_evidence_json is null or json_valid(completion_evidence_json)),
  settled_at integer,
  check (
    (
      status = 'settled' and input_bytes_used is not null and result_bytes_used is not null
      and evidence_bytes_used is not null and completion_evidence_json is not null and settled_at is not null
    )
    or (
      status in ('reserved', 'uncertain') and input_bytes_used is null and result_bytes_used is null
      and evidence_bytes_used is null and completion_evidence_json is null and settled_at is null
    )
  )
);

-- Rows present before ADR-0043 cannot be retroactively assigned today's
-- defaults. Preserve that fact explicitly so replay never invents capacity.
insert into run_resource_budgets (run_id, policy_fingerprint, legacy_unbounded)
select
  id,
  'legacy-unbounded' as policy_fingerprint,
  1 as legacy_unbounded
from workflow_runs
where id = root_run_id;

create index activity_attempt_resource_reservations_run_status_idx
on activity_attempt_resource_reservations (run_id, status);

create trigger activity_attempt_resource_reservations_same_root
before insert on activity_attempt_resource_reservations
when
  not exists (
    select 1 from activity_attempts
    inner join activities on activity_attempts.activity_id = activities.id
    inner join workflow_runs on activities.run_id = workflow_runs.id
    where activity_attempts.id = new.attempt_id and workflow_runs.root_run_id = new.run_id
  )
begin
  select raise(abort, 'attempt resource reservation must use the activity root run');
end;

create trigger activity_attempt_resource_reservations_settlement_is_fenced
before update on activity_attempt_resource_reservations
when
  old.status = 'settled'
  or old.attempt_id <> new.attempt_id
  or old.run_id <> new.run_id
  or old.input_bytes_reserved <> new.input_bytes_reserved
  or old.result_bytes_reserved <> new.result_bytes_reserved
  or old.evidence_bytes_reserved <> new.evidence_bytes_reserved
  or (old.status = 'uncertain' and new.status = 'reserved')
begin
  select raise(abort, 'resource reservation transition is immutable or invalid');
end;
