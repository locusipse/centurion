alter table model_attempt_adapter_snapshots
add column record_version integer not null default 1 check (record_version in (1, 2));

alter table model_attempt_adapter_snapshots
add column response_schema_json text check (
  response_schema_json is null
  or (length(response_schema_json) between 2 and 131072 and json_valid(response_schema_json))
);

create trigger model_attempt_adapter_snapshots_validate_response_schema
before insert on model_attempt_adapter_snapshots
when
  (new.record_version = 1 and new.response_schema_json is not null)
  or (new.record_version = 2 and new.response_schema_json is null)
begin
  select raise(abort, 'attempt adapter snapshot version and response schema disagree');
end;
