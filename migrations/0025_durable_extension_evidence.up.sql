-- Fenced durable extension evidence required by ADR-0045. An executing
-- handler publishes an immutable record before it starts an effect, after it
-- establishes process identity, and once the outcome is known. Recovery reads
-- these rows to distinguish "the effect provably never started" from "the
-- outcome cannot be determined", which a single per-attempt dispatch enum
-- cannot express.
create table activity_effect_records (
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
  -- Caller-chosen and attempt-scoped: a later attempt reusing the same logical
  -- key gets its own row, so a retry can never inherit an earlier attempt's
  -- intent and skip the commit that makes absence provable.
  operation_key text not null check (length(operation_key) between 1 and 512),
  record_kind text not null check (record_kind in (
    'intent', 'checkpoint', 'evidence'
  )),
  content_json text not null check (json_valid(content_json)),
  content_sha256 text not null check (
    length(content_sha256) = 64
    and content_sha256 = lower(content_sha256)
    and content_sha256 not glob '*[^0-9a-f]*'
  ),
  cancellation_generation integer not null check (cancellation_generation >= 0),
  lease_generation integer not null check (lease_generation >= 0),
  -- An obsolete generation may document a prior effect but may never admit a
  -- new one, so only evidence is ever recorded as documentary.
  disposition text not null check (
    disposition in ('admitted', 'documentary')
    and (disposition = 'admitted' or record_kind = 'evidence')
  ),
  -- Terminality is a durable, constrained column rather than a convention
  -- buried in the content, so recovery can prove an outcome without parsing
  -- caller-defined JSON.
  terminal integer not null check (
    terminal in (0, 1)
    and (terminal = 0 or record_kind = 'evidence')
  ),
  -- Process identity is typed and complete or wholly absent. A pid alone is
  -- never ownership: the start token separates a reused pid from the original
  -- process, the group establishes process-tree ownership, and operation_key
  -- above names the operation the process was started for.
  process_pid integer check (process_pid is null or process_pid > 0),
  process_start_token text check (
    process_start_token is null
    or length(process_start_token) between 1 and 256
  ),
  process_group text check (
    process_group is null
    or length(process_group) between 1 and 256
  ),
  staged_object_key text check (
    staged_object_key is null
    or length(staged_object_key) between 1 and 512
  ),
  published_at integer not null,
  unique (attempt_id, operation_key),
  -- A table constraint, because it spans columns: process identity is either
  -- wholly recorded on a checkpoint or wholly absent, so a partial identity can
  -- never be mistaken for a complete one.
  check (
    (
      process_pid is null
      and process_start_token is null
      and process_group is null
    )
    or (
      process_pid is not null
      and process_start_token is not null
      and process_group is not null
      and record_kind = 'checkpoint'
    )
  )
);

create index activity_effect_records_activity_idx
on activity_effect_records (activity_id, published_at, id);

create index activity_effect_records_attempt_kind_idx
on activity_effect_records (attempt_id, record_kind, disposition);

-- Reference-aware staging reclamation: staging named by any record is
-- retained, so evidence proving a completed effect stays readable long after
-- the attempt that wrote it ended.
create index activity_effect_records_staged_object_idx
on activity_effect_records (staged_object_key)
where staged_object_key is not null;

create trigger activity_effect_records_attempt_matches_activity
before insert on activity_effect_records
when
  not exists (
    select 1 from activity_attempts
    where
      activity_attempts.id = new.attempt_id
      and activity_attempts.activity_id = new.activity_id
  )
begin
  select raise(abort, 'an effect record attempt must belong to its activity');
end;

-- The observable half of the "no effect may start before its intent record
-- commits" rule: a record cannot document an effect that was never admitted.
create trigger activity_effect_records_require_admitted_intent
before insert on activity_effect_records
when
  new.record_kind <> 'intent'
  and not exists (
    select 1 from activity_effect_records
    where
      activity_effect_records.attempt_id = new.attempt_id
      and activity_effect_records.record_kind = 'intent'
      and activity_effect_records.disposition = 'admitted'
  )
begin
  select raise(abort, 'an effect record requires an admitted intent for its attempt');
end;

create trigger activity_effect_records_are_immutable
before update on activity_effect_records
begin
  select raise(abort, 'activity effect records are immutable');
end;

create trigger activity_effect_records_are_not_deleted
before delete on activity_effect_records
begin
  select raise(abort, 'activity effect records are durable evidence and are not deleted');
end;
