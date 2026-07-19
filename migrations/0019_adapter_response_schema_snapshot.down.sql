create temporary table migration_0019_downgrade_guard (
  value integer check (value = 0)
);

insert into migration_0019_downgrade_guard (value)
select count(*) from model_attempt_adapter_snapshots
where record_version = 2;

drop table migration_0019_downgrade_guard;
drop trigger model_attempt_adapter_snapshots_validate_response_schema;
drop trigger model_attempt_adapter_snapshots_are_immutable;
alter table model_attempt_adapter_snapshots drop column response_schema_json;
alter table model_attempt_adapter_snapshots drop column record_version;
create trigger model_attempt_adapter_snapshots_are_immutable before update on model_attempt_adapter_snapshots
begin select raise(abort, 'attempt adapter snapshots are immutable'); end;
