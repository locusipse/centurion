-- Immutable implementation-contract references required by ADR-0044. An
-- activity scheduled by a registered extension pins the exact contract it was
-- admitted under, so a later build can never resolve that row to a different
-- implementation. Rows scheduled before this migration keep a null reference
-- and retain their legacy builtin meaning.
create table activity_contracts (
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
  contract_namespace text not null check (length(contract_namespace) > 0),
  contract_name text not null check (length(contract_name) > 0),
  contract_version integer not null check (contract_version > 0),
  qualified_name text not null check (
    qualified_name = contract_namespace || '.' || contract_name || '@' || contract_version
  ),
  input_schema_digest text not null check (
    length(input_schema_digest) = 64
    and input_schema_digest = lower(input_schema_digest)
    and input_schema_digest not glob '*[^0-9a-f]*'
  ),
  result_schema_digest text not null check (
    length(result_schema_digest) = 64
    and result_schema_digest = lower(result_schema_digest)
    and result_schema_digest not glob '*[^0-9a-f]*'
  ),
  result_nullable integer not null check (result_nullable in (0, 1)),
  effect_class text not null check (effect_class in (
    'pure', 'idempotent', 'reconcilable', 'at_most_once', 'unsafe'
  )),
  required_capabilities_json text not null check (
    json_valid(required_capabilities_json)
    and json_type(required_capabilities_json) = 'array'
  ),
  max_concurrent_attempts integer not null check (max_concurrent_attempts > 0),
  recorded_at integer not null,
  -- The whole frozen tuple is the identity: two contracts that differ in any
  -- field are two rows, so a redefined implementation never overwrites the
  -- contract an older activity already resolved.
  unique (
    qualified_name, input_schema_digest, result_schema_digest, result_nullable,
    effect_class, required_capabilities_json, max_concurrent_attempts
  )
);

create index activity_contracts_qualified_name_idx
on activity_contracts (qualified_name, recorded_at);

create trigger activity_contracts_are_immutable
before update on activity_contracts
begin
  select raise(abort, 'activity contracts are immutable');
end;

-- Nullable by construction: a null reference is the legacy builtin contract,
-- which is exactly what every row written before this migration means.
alter table activities add column contract_id text references activity_contracts (id) on delete restrict;

create index activities_contract_idx
on activities (contract_id, status)
where contract_id is not null;

create trigger activities_contract_reference_is_consistent
before insert on activities
when
  new.contract_id is not null
  and not exists (
    select 1 from activity_contracts
    where
      activity_contracts.id = new.contract_id
      and activity_contracts.qualified_name = new.activity_type
      and activity_contracts.effect_class = new.effect_class
  )
begin
  select raise(abort, 'activity contract reference must match its activity type and effect class');
end;

create trigger activities_contract_reference_is_immutable
before update on activities
when old.contract_id is not new.contract_id
begin
  select raise(abort, 'activity contract reference is immutable');
end;
