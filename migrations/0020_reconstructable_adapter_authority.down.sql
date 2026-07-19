pragma defer_foreign_keys = on;

create temporary table migration_0020_downgrade_guard (
  value integer check (value = 0)
);

insert into migration_0020_downgrade_guard (value)
select count(*) from model_attempt_adapter_snapshots
where
  routing_authority_kind <> 'console_turn'
  or adapter_manifest_json is not null
  or tool_presentation_json is not null
  or identity_rules_sha256 is not null;

drop table migration_0020_downgrade_guard;
drop trigger model_attempt_adapter_snapshots_validate_authority;
drop trigger model_attempt_adapter_snapshots_validate_lineage;
drop trigger model_attempt_adapter_snapshots_are_immutable;
drop trigger model_attempt_adapter_snapshots_are_not_deleted;

create table model_attempt_adapter_snapshots_prior (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  attempt_id text not null unique references model_attempts (id) on delete restrict,
  turn_id text not null references agent_turns (id) on delete restrict,
  provider text not null check (length(provider) between 1 and 128),
  model text not null check (length(model) between 1 and 256),
  adapter_profile text not null check (length(adapter_profile) between 1 and 128),
  adapter_version text not null check (length(adapter_version) between 1 and 128),
  adapter_sha256 text not null check (length(adapter_sha256) = 64 and adapter_sha256 not glob '*[^0-9a-f]*'),
  capabilities_json text not null check (json_valid(capabilities_json)),
  capabilities_sha256 text not null check (length(capabilities_sha256) = 64 and capabilities_sha256 not glob '*[^0-9a-f]*'),
  prompt_compiler_version text not null check (length(prompt_compiler_version) between 1 and 128),
  tokenizer_version text not null check (length(tokenizer_version) between 1 and 128),
  tool_presentation_sha256 text not null check (
    length(tool_presentation_sha256) = 64 and tool_presentation_sha256 not glob '*[^0-9a-f]*'
  ),
  response_schema_sha256 text not null check (
    length(response_schema_sha256) = 64 and response_schema_sha256 not glob '*[^0-9a-f]*'
  ),
  identity_rules_json text not null check (json_valid(identity_rules_json)),
  routing_snapshot_id text not null references console_turn_routing_snapshots (id) on delete restrict,
  route_candidate_ordinal integer not null check (route_candidate_ordinal > 0),
  input_checkpoint_sha256 text not null check (
    length(input_checkpoint_sha256) = 64 and input_checkpoint_sha256 not glob '*[^0-9a-f]*'
  ),
  created_at integer not null,
  record_version integer not null default 1 check (record_version in (1, 2)),
  response_schema_json text check (
    response_schema_json is null
    or (length(response_schema_json) between 2 and 131072 and json_valid(response_schema_json))
  ),
  foreign key (routing_snapshot_id, route_candidate_ordinal)
  references console_turn_route_candidates (routing_snapshot_id, ordinal) on delete restrict
);

insert into model_attempt_adapter_snapshots_prior (
  id, attempt_id, turn_id, provider, model, adapter_profile, adapter_version,
  adapter_sha256, capabilities_json, capabilities_sha256, prompt_compiler_version,
  tokenizer_version, tool_presentation_sha256, response_schema_sha256,
  identity_rules_json, routing_snapshot_id, route_candidate_ordinal,
  input_checkpoint_sha256, created_at, record_version, response_schema_json
)
select
  id,
  attempt_id,
  turn_id,
  provider,
  model,
  adapter_profile,
  adapter_version,
  adapter_sha256,
  capabilities_json,
  capabilities_sha256,
  prompt_compiler_version,
  tokenizer_version,
  tool_presentation_sha256,
  response_schema_sha256,
  identity_rules_json,
  routing_snapshot_id,
  route_candidate_ordinal,
  input_checkpoint_sha256,
  created_at,
  record_version,
  response_schema_json
from model_attempt_adapter_snapshots;

drop table model_attempt_adapter_snapshots;
alter table model_attempt_adapter_snapshots_prior rename to model_attempt_adapter_snapshots;

create trigger model_attempt_adapter_snapshots_validate_response_schema
before insert on model_attempt_adapter_snapshots
when
  (new.record_version = 1 and new.response_schema_json is not null)
  or (new.record_version = 2 and new.response_schema_json is null)
begin
  select raise(abort, 'attempt adapter snapshot version and response schema disagree');
end;

create trigger model_attempt_adapter_snapshots_validate_lineage
before insert on model_attempt_adapter_snapshots
when
  not exists (
    select 1 from model_attempts
    inner join agent_turn_checkpoints on model_attempts.input_checkpoint_id = agent_turn_checkpoints.id
    where
      model_attempts.id = new.attempt_id and model_attempts.record_version = 2
      and model_attempts.turn_id = new.turn_id and model_attempts.provider = new.provider
      and model_attempts.model = new.model and model_attempts.adapter_snapshot_id = new.id
      and model_attempts.turn_routing_snapshot_id = new.routing_snapshot_id
      and model_attempts.turn_route_candidate_ordinal = new.route_candidate_ordinal
      and agent_turn_checkpoints.turn_id = new.turn_id
      and agent_turn_checkpoints.content_sha256 = new.input_checkpoint_sha256
  )
begin
  select raise(abort, 'attempt adapter snapshot does not match frozen attempt lineage');
end;

create trigger model_attempt_adapter_snapshots_are_immutable before update on model_attempt_adapter_snapshots
begin select raise(abort, 'attempt adapter snapshots are immutable'); end;
create trigger model_attempt_adapter_snapshots_are_not_deleted before delete on model_attempt_adapter_snapshots
begin select raise(abort, 'attempt adapter snapshots are immutable'); end;
