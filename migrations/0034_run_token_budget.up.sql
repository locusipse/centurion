-- A root run's token ceiling and the per-attempt token reservations charged
-- against it (ADR-0070, task 6601).
--
-- `token_ceiling` is the frozen budget snapshot's `tokens` key: NULL means the
-- run is unbounded in tokens, which is every run admitted before this
-- migration and every run whose policy sets no `token_limit`. Nothing gains or
-- loses capacity by upgrade.
alter table run_resource_budgets
add column token_ceiling integer check (token_ceiling is null or token_ceiling > 0);

alter table run_resource_budgets
add column tokens_used integer not null default 0 check (tokens_used >= 0);

-- activity_attempt_token_reservations: tokens one provider attempt holds
-- against its root run's ceiling. A table of its own rather than columns on
-- activity_attempt_resource_reservations: bytes settle when the worker
-- records completion, tokens when the handler reads the vendor's terminal
-- object, and tokens can stay uncertain after the byte row is settled, which
-- that table's fence forbids touching.
--
-- `basis` says what a settlement charged: `reported` (the vendor's own usage
-- from a trusted terminal object) or `reserved_maximum` (no usage, and the
-- process group is known gone, so nothing more can be spent). `overran` marks
-- a reported total above the reservation, charged in full rather than hidden.
create table activity_attempt_token_reservations (
  attempt_id text primary key not null references activity_attempts (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  tokens_reserved integer not null check (tokens_reserved > 0),
  status text not null check (status in ('reserved', 'settled', 'uncertain')),
  tokens_used integer check (tokens_used is null or tokens_used >= 0),
  basis text check (basis is null or basis in ('reported', 'reserved_maximum')),
  overran integer check (overran is null or overran in (0, 1)),
  settlement_evidence_json text check (settlement_evidence_json is null or json_valid(settlement_evidence_json)),
  reserved_at integer not null check (reserved_at > 0),
  settled_at integer,
  check (
    (
      status = 'settled' and tokens_used is not null and basis is not null and overran is not null
      and settlement_evidence_json is not null and settled_at is not null
    )
    or (
      status in ('reserved', 'uncertain') and tokens_used is null and basis is null and overran is null
      and settlement_evidence_json is null and settled_at is null
    )
  )
);

create index activity_attempt_token_reservations_run_status_idx
on activity_attempt_token_reservations (run_id, status);

create trigger activity_attempt_token_reservations_same_root
before insert on activity_attempt_token_reservations
when
  not exists (
    select 1 from activity_attempts
    inner join activities on activity_attempts.activity_id = activities.id
    inner join workflow_runs on activities.run_id = workflow_runs.id
    where activity_attempts.id = new.attempt_id and workflow_runs.root_run_id = new.run_id
  )
begin
  select raise(abort, 'attempt token reservation must use the activity root run');
end;

create trigger activity_attempt_token_reservations_settlement_is_fenced
before update on activity_attempt_token_reservations
when
  old.status = 'settled'
  or old.attempt_id <> new.attempt_id
  or old.run_id <> new.run_id
  or old.tokens_reserved <> new.tokens_reserved
  or old.reserved_at <> new.reserved_at
  or (old.status = 'uncertain' and new.status = 'reserved')
begin
  select raise(abort, 'token reservation transition is immutable or invalid');
end;
