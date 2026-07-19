pragma defer_foreign_keys = on;

drop trigger model_attempt_adapter_snapshots_validate_response_schema;
drop trigger model_attempt_adapter_snapshots_validate_lineage;
drop trigger model_attempt_adapter_snapshots_are_immutable;
drop trigger model_attempt_adapter_snapshots_are_not_deleted;

create table model_attempt_adapter_snapshots_next (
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
  routing_snapshot_id text not null,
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
  routing_authority_kind text not null check (routing_authority_kind in ('console_turn', 'workflow_profile')),
  adapter_manifest_json text check (
    adapter_manifest_json is null
    or (length(adapter_manifest_json) between 2 and 65536 and json_valid(adapter_manifest_json))
  ),
  tool_presentation_json text check (
    tool_presentation_json is null
    or (length(tool_presentation_json) between 2 and 262144 and json_valid(tool_presentation_json))
  ),
  identity_rules_sha256 text check (
    identity_rules_sha256 is null
    or (length(identity_rules_sha256) = 64 and identity_rules_sha256 not glob '*[^0-9a-f]*')
  )
);

insert into model_attempt_adapter_snapshots_next (
  id, attempt_id, turn_id, provider, model, adapter_profile, adapter_version,
  adapter_sha256, capabilities_json, capabilities_sha256, prompt_compiler_version,
  tokenizer_version, tool_presentation_sha256, response_schema_sha256,
  identity_rules_json, routing_snapshot_id, route_candidate_ordinal,
  input_checkpoint_sha256, created_at, record_version, response_schema_json,
  routing_authority_kind, adapter_manifest_json, tool_presentation_json,
  identity_rules_sha256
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
  response_schema_json,
  'console_turn' as routing_authority_kind,
  null as adapter_manifest_json,
  null as tool_presentation_json,
  null as identity_rules_sha256
from model_attempt_adapter_snapshots;

drop table model_attempt_adapter_snapshots;
alter table model_attempt_adapter_snapshots_next rename to model_attempt_adapter_snapshots;

create trigger model_attempt_adapter_snapshots_validate_authority
before insert on model_attempt_adapter_snapshots
when
  (new.record_version = 1 and (
    new.response_schema_json is not null or new.adapter_manifest_json is not null
    or new.tool_presentation_json is not null or new.identity_rules_sha256 is not null
    or new.routing_authority_kind <> 'console_turn'
  ))
  or (new.record_version = 2 and (
    new.response_schema_json is null or new.adapter_manifest_json is null
    or new.tool_presentation_json is null or new.identity_rules_sha256 is null
  ))
begin
  select raise(abort, 'attempt adapter snapshot version and reconstructable authority disagree');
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
      and agent_turn_checkpoints.turn_id = new.turn_id
      and agent_turn_checkpoints.content_sha256 = new.input_checkpoint_sha256
      and (
        (
          new.routing_authority_kind = 'console_turn'
          and model_attempts.turn_routing_snapshot_id = new.routing_snapshot_id
          and model_attempts.turn_route_candidate_ordinal = new.route_candidate_ordinal
          and exists (
            select 1
            from console_turn_route_candidates as candidates
            where
              candidates.routing_snapshot_id = new.routing_snapshot_id
              and candidates.ordinal = new.route_candidate_ordinal
              and candidates.provider = new.provider
              and candidates.model = new.model
          )
        )
        or (
          new.routing_authority_kind = 'workflow_profile'
          and model_attempts.turn_routing_snapshot_id is null
          and model_attempts.turn_route_candidate_ordinal is null
          and new.routing_snapshot_id = new.turn_id
          and exists (
            select 1
            from agent_turns as turns
            inner join agent_sessions as sessions on turns.session_id = sessions.id
            inner join agent_turn_checkpoints as input on turns.initial_checkpoint_id = input.id
            cross join json_each(input.checkpoint_json, '$.routing.candidates') as candidate
            where
              turns.id = new.turn_id
              and json_extract(input.checkpoint_json, '$.routing.mode') = 'workflow'
              and json_extract(input.checkpoint_json, '$.routing.profile') = sessions.model_profile
              and cast(candidate.key as integer) + 1 = new.route_candidate_ordinal
              and json_extract(candidate.value, '$.provider') = new.provider
              and json_extract(candidate.value, '$.model') = new.model
              and json_extract(candidate.value, '$.endpoint_adapter') = model_attempts.endpoint_adapter
              and json_extract(candidate.value, '$.registry_entry_version') = model_attempts.registry_entry_version
              and json_extract(candidate.value, '$.registry_generation') = model_attempts.registry_generation
              and json_extract(candidate.value, '$.discovery_snapshot_id') = model_attempts.discovery_snapshot_id
              and json_extract(candidate.value, '$.qualification_hash') = model_attempts.qualification_hash
          )
        )
      )
  )
begin
  select raise(abort, 'attempt adapter snapshot does not match frozen attempt lineage');
end;

create trigger model_attempt_adapter_snapshots_are_immutable before update on model_attempt_adapter_snapshots
begin select raise(abort, 'attempt adapter snapshots are immutable'); end;
create trigger model_attempt_adapter_snapshots_are_not_deleted before delete on model_attempt_adapter_snapshots
begin select raise(abort, 'attempt adapter snapshots are immutable'); end;
