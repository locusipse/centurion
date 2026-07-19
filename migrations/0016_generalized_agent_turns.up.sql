pragma defer_foreign_keys = on;

-- Existing rows retain their version-1 shape. Version 2 binds every attempt to
-- one logical turn, one accepted input checkpoint, and one frozen adapter.
alter table model_attempts add column record_version integer not null default 1 check (record_version in (1, 2));
alter table model_attempts add column turn_id text references agent_turns (id) on delete restrict;
alter table model_attempts add column continuation_ordinal integer check (continuation_ordinal > 0);
alter table model_attempts add column input_checkpoint_id text references agent_turn_checkpoints (id) on delete restrict;
alter table model_attempts add column adapter_snapshot_id text references model_attempt_adapter_snapshots (id) on delete restrict;

alter table tool_calls add column record_version integer not null default 1 check (record_version in (1, 2));
alter table tool_calls add column turn_id text references agent_turns (id) on delete restrict;
alter table tool_calls add column input_checkpoint_id text references agent_turn_checkpoints (id) on delete restrict;
alter table tool_calls add column batch_ordinal integer check (batch_ordinal > 0);
alter table tool_calls add column batch_position integer check (batch_position > 0);

create table agent_turns (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  session_id text not null references agent_sessions (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  run_id text not null references workflow_runs (id) on delete restrict,
  activity_id text not null references activities (id) on delete restrict,
  console_turn_id text references console_turns (id) on delete restrict,
  status text not null check (status in (
    'prepared', 'model_pending', 'model_streaming', 'tool_calls_pending',
    'tool_results_recorded', 'response_complete', 'response_partial',
    'response_ambiguous', 'failed', 'cancelled', 'deadline_exceeded'
  )),
  generation integer not null check (generation > 0),
  initial_checkpoint_id text not null references agent_turn_checkpoints (id) on delete restrict,
  current_checkpoint_id text not null references agent_turn_checkpoints (id) on delete restrict,
  budget_json text not null check (json_valid(budget_json) and length(cast(budget_json as blob)) <= 16384),
  budget_sha256 text not null check (
    length(budget_sha256) = 64 and budget_sha256 = lower(budget_sha256)
    and budget_sha256 not glob '*[^0-9a-f]*'
  ),
  accepted_response_sha256 text check (
    accepted_response_sha256 is null or (
      length(accepted_response_sha256) = 64 and accepted_response_sha256 = lower(accepted_response_sha256)
      and accepted_response_sha256 not glob '*[^0-9a-f]*'
    )
  ),
  accepted_response_ref text check (
    accepted_response_ref is null or length(accepted_response_ref) between 1 and 512
  ),
  failure_class text check (
    failure_class is null or (
      length(failure_class) between 1 and 128 and failure_class = lower(failure_class)
      and failure_class not glob '*[^a-z0-9_.-]*'
    )
  ),
  run_control_generation integer not null check (run_control_generation >= 0),
  cancellation_generation integer not null check (cancellation_generation >= 0),
  deadline_at integer,
  created_at integer not null,
  updated_at integer not null,
  completed_at integer,
  unique (session_id, ordinal),
  unique (id, session_id),
  check (
    (
      status = 'response_complete' and accepted_response_sha256 is not null
      and accepted_response_ref is not null and failure_class is null and completed_at is not null
    )
    or (
      status in ('response_partial', 'response_ambiguous', 'failed', 'cancelled', 'deadline_exceeded')
      and accepted_response_sha256 is null and accepted_response_ref is null
      and failure_class is not null and completed_at is not null
    )
    or (
      status in ('prepared', 'model_pending', 'model_streaming', 'tool_calls_pending', 'tool_results_recorded')
      and accepted_response_sha256 is null and accepted_response_ref is null
      and failure_class is null and completed_at is null
    )
  )
);

create table agent_turn_checkpoints (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  turn_id text not null references agent_turns (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  kind text not null check (kind in ('input', 'tool_results', 'handoff', 'response')),
  checkpoint_json text not null check (json_valid(checkpoint_json) and length(cast(checkpoint_json as blob)) <= 1048576),
  content_sha256 text not null check (
    length(content_sha256) = 64 and content_sha256 = lower(content_sha256)
    and content_sha256 not glob '*[^0-9a-f]*'
  ),
  source_reference_sha256 text not null check (
    length(source_reference_sha256) = 64 and source_reference_sha256 = lower(source_reference_sha256)
    and source_reference_sha256 not glob '*[^0-9a-f]*'
  ),
  context_references_json text not null check (
    json_valid(context_references_json) and json_type(context_references_json) = 'array'
  ),
  entry_references_json text not null check (
    json_valid(entry_references_json) and json_type(entry_references_json) = 'array'
  ),
  tool_call_references_json text not null check (
    json_valid(tool_call_references_json) and json_type(tool_call_references_json) = 'array'
  ),
  artifact_references_json text not null check (
    json_valid(artifact_references_json) and json_type(artifact_references_json) = 'array'
  ),
  remaining_budget_json text not null check (
    json_valid(remaining_budget_json) and length(cast(remaining_budget_json as blob)) <= 16384
  ),
  created_at integer not null,
  unique (turn_id, ordinal),
  unique (id, turn_id)
);

create trigger agent_turns_validate_lineage
before insert on agent_turns
when
  not exists (
    select 1 from agent_sessions
    inner join activities on agent_sessions.activity_id = activities.id
    where
      agent_sessions.id = new.session_id and agent_sessions.run_id = new.run_id
      and activities.id = new.activity_id and activities.run_id = new.run_id
  )
  or (new.console_turn_id is not null and not exists (
    select 1 from console_turns
    where console_turns.id = new.console_turn_id and console_turns.run_id = new.run_id
  ))
begin
  select raise(abort, 'agent turn has invalid session, activity, run, or console lineage');
end;

create trigger agent_turns_require_next_ordinal
before insert on agent_turns
when
  new.ordinal <> coalesce((
    select max(agent_turns.ordinal) + 1 from agent_turns
    where agent_turns.session_id = new.session_id
  ), 1)
begin
  select raise(abort, 'agent turn ordinal must be next');
end;

create trigger agent_turns_require_initial_checkpoint
before insert on agent_turns
when new.initial_checkpoint_id <> new.current_checkpoint_id
begin
  select raise(abort, 'new agent turn must start at its initial checkpoint');
end;

create trigger agent_turns_validate_checkpoint_update
before update of current_checkpoint_id on agent_turns
when
  new.current_checkpoint_id = old.current_checkpoint_id
  or not exists (
    select 1 from agent_turn_checkpoints as next
    inner join agent_turn_checkpoints as prior on prior.id = old.current_checkpoint_id
    where
      next.id = new.current_checkpoint_id and next.turn_id = old.id
      and prior.turn_id = old.id and next.ordinal = prior.ordinal + 1
  )
begin
  select raise(abort, 'agent turn current checkpoint must advance exactly once');
end;

create trigger agent_turns_terminal_are_immutable
before update on agent_turns
when old.status in ('response_complete', 'response_partial', 'response_ambiguous', 'failed', 'cancelled', 'deadline_exceeded')
begin
  select raise(abort, 'terminal agent turns are immutable');
end;

create trigger agent_turns_frozen_fields_are_immutable
before update on agent_turns
when
  old.id is not new.id or old.session_id is not new.session_id or old.ordinal is not new.ordinal
  or old.run_id is not new.run_id or old.activity_id is not new.activity_id
  or old.console_turn_id is not new.console_turn_id or old.initial_checkpoint_id is not new.initial_checkpoint_id
  or old.budget_json is not new.budget_json or old.budget_sha256 is not new.budget_sha256
  or old.created_at is not new.created_at
begin
  select raise(abort, 'agent turn lineage and admitted authority are immutable');
end;

create trigger agent_turns_are_not_deleted before delete on agent_turns
begin select raise(abort, 'agent turns are durable lineage'); end;

create trigger agent_turn_checkpoints_require_next_ordinal
before insert on agent_turn_checkpoints
when
  new.ordinal <> coalesce((
    select max(agent_turn_checkpoints.ordinal) + 1 from agent_turn_checkpoints
    where agent_turn_checkpoints.turn_id = new.turn_id
  ), 1)
  or (
    new.ordinal = 1
    and (
      new.kind <> 'input'
      or not exists (
        select 1 from agent_turns
        where
          agent_turns.id = new.turn_id
          and agent_turns.initial_checkpoint_id = new.id
          and agent_turns.current_checkpoint_id = new.id
      )
    )
  )
begin
  select raise(abort, 'agent turn checkpoint ordinal or initial binding is invalid');
end;

create trigger agent_turn_checkpoints_are_immutable before update on agent_turn_checkpoints
begin select raise(abort, 'agent turn checkpoints are append-only'); end;
create trigger agent_turn_checkpoints_are_not_deleted before delete on agent_turn_checkpoints
begin select raise(abort, 'agent turn checkpoints are append-only'); end;

create table model_attempt_adapter_snapshots (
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
  routing_authority_kind text not null check (routing_authority_kind in ('console_turn', 'workflow_profile'))
);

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
            select 1 from console_turn_route_candidates
            where routing_snapshot_id = new.routing_snapshot_id
              and ordinal = new.route_candidate_ordinal
              and provider = new.provider and model = new.model
          )
        )
        or (
          new.routing_authority_kind = 'workflow_profile'
          and model_attempts.turn_routing_snapshot_id is null
          and model_attempts.turn_route_candidate_ordinal is null
          and new.routing_snapshot_id = new.turn_id
          and exists (
            select 1
            from agent_turns turns
            join agent_sessions sessions on sessions.id = turns.session_id
            join agent_turn_checkpoints input on input.id = turns.initial_checkpoint_id
            join json_each(input.checkpoint_json, '$.routing.candidates') candidate
            where turns.id = new.turn_id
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

create trigger model_attempts_validate_generalized_lineage
before insert on model_attempts
when
  (new.record_version = 1 and (
    new.turn_id is not null or new.continuation_ordinal is not null
    or new.input_checkpoint_id is not null or new.adapter_snapshot_id is not null
  ))
  or (new.record_version = 2 and (
    new.turn_id is null or new.continuation_ordinal is null
    or new.input_checkpoint_id is null or new.adapter_snapshot_id is null
    or not exists (
      select 1 from agent_turn_checkpoints
      where
        agent_turn_checkpoints.id = new.input_checkpoint_id
        and agent_turn_checkpoints.turn_id = new.turn_id
    )
  ))
begin
  select raise(abort, 'model attempt version and generalized lineage disagree');
end;

create trigger model_attempts_generalized_fields_are_immutable
before update on model_attempts
when
  old.record_version is not new.record_version or old.turn_id is not new.turn_id
  or old.continuation_ordinal is not new.continuation_ordinal
  or old.input_checkpoint_id is not new.input_checkpoint_id
  or old.adapter_snapshot_id is not new.adapter_snapshot_id
begin
  select raise(abort, 'model attempt generalized lineage is immutable');
end;

create unique index model_attempts_turn_continuation_idx
on model_attempts (turn_id, continuation_ordinal)
where record_version = 2;

create trigger tool_calls_validate_generalized_lineage
before insert on tool_calls
when
  (new.record_version = 1 and (
    new.turn_id is not null or new.input_checkpoint_id is not null
    or new.batch_ordinal is not null or new.batch_position is not null
  ))
  or (new.record_version = 2 and (
    new.turn_id is null or new.input_checkpoint_id is null
    or new.batch_ordinal is null or new.batch_position is null
    or not exists (
      select 1 from agent_turn_checkpoints
      where
        agent_turn_checkpoints.id = new.input_checkpoint_id
        and agent_turn_checkpoints.turn_id = new.turn_id
    )
    or not exists (
      select 1 from model_attempts
      where
        model_attempts.id = new.model_attempt_id and model_attempts.turn_id = new.turn_id
        and model_attempts.record_version = 2
    )
  ))
begin
  select raise(abort, 'tool call version and generalized lineage disagree');
end;

create trigger tool_calls_generalized_fields_are_immutable
before update on tool_calls
when
  old.record_version is not new.record_version or old.turn_id is not new.turn_id
  or old.input_checkpoint_id is not new.input_checkpoint_id
  or old.batch_ordinal is not new.batch_ordinal or old.batch_position is not new.batch_position
begin
  select raise(abort, 'tool call generalized lineage is immutable');
end;

create unique index tool_calls_turn_batch_position_idx
on tool_calls (turn_id, batch_ordinal, batch_position)
where record_version = 2;

create table artifacts (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  record_version integer not null default 1 check (record_version = 1),
  run_id text not null references workflow_runs (id) on delete restrict,
  session_id text references agent_sessions (id) on delete restrict,
  workspace_id text references workspaces (id) on delete restrict,
  kind text not null check (kind in ('text', 'binary', 'structured')),
  title text not null check (length(title) between 1 and 512),
  storage_uri text not null check (length(storage_uri) between 1 and 2048),
  git_sha text,
  content_sha256 text not null check (length(content_sha256) = 64 and content_sha256 not glob '*[^0-9a-f]*'),
  byte_size integer not null check (byte_size >= 0),
  media_type text not null check (length(media_type) between 1 and 255),
  storage_class text not null check (storage_class in ('inline', 'managed_file', 'external')),
  chunk_size integer not null check (chunk_size > 0),
  inline_content text,
  metadata_json text not null default '{}' check (json_valid(metadata_json)),
  retention_expires_at integer,
  audit_hold integer not null default 0 check (audit_hold in (0, 1)),
  created_at integer not null,
  check ((storage_class = 'inline') = (inline_content is not null)),
  check (inline_content is null or length(cast(inline_content as blob)) = byte_size)
);

create trigger artifacts_frozen_fields_are_immutable before update on artifacts
when
  old.id is not new.id or old.record_version is not new.record_version
  or old.run_id is not new.run_id or old.session_id is not new.session_id
  or old.workspace_id is not new.workspace_id or old.kind is not new.kind
  or old.title is not new.title or old.storage_uri is not new.storage_uri
  or old.git_sha is not new.git_sha or old.content_sha256 is not new.content_sha256
  or old.byte_size is not new.byte_size or old.media_type is not new.media_type
  or old.storage_class is not new.storage_class or old.chunk_size is not new.chunk_size
  or old.inline_content is not new.inline_content or old.metadata_json is not new.metadata_json
  or old.created_at is not new.created_at
begin select raise(abort, 'published artifact authority is immutable'); end;
create trigger artifacts_are_not_deleted before delete on artifacts
begin select raise(abort, 'published artifacts are durable'); end;

create table artifact_uploads (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  principal text not null check (length(principal) between 1 and 512),
  begin_rpc_request_id integer not null unique references rpc_requests (id) on delete restrict,
  console_session_id text not null references console_sessions (id) on delete restrict,
  run_id text not null references workflow_runs (id) on delete restrict,
  workspace_id text references workspaces (id) on delete restrict,
  kind text not null check (kind in ('text', 'binary', 'structured')),
  media_type text not null check (length(media_type) between 1 and 255),
  declared_size integer not null check (declared_size >= 0),
  declared_sha256 text not null check (length(declared_sha256) = 64 and declared_sha256 not glob '*[^0-9a-f]*'),
  temp_object_key text not null unique check (length(temp_object_key) between 1 and 512),
  status text not null check (status in ('staging', 'committing', 'committed', 'aborted', 'expired', 'failed')),
  generation integer not null check (generation > 0),
  committed_offset integer not null check (committed_offset >= 0 and committed_offset <= declared_size),
  chunk_size integer not null check (chunk_size > 0),
  artifact_id text unique references artifacts (id) on delete restrict,
  created_at integer not null,
  updated_at integer not null,
  expires_at integer not null,
  check (
    (status = 'committed' and artifact_id is not null and committed_offset = declared_size)
    or (status <> 'committed' and artifact_id is null)
  )
);

create trigger artifact_uploads_frozen_fields_are_immutable before update on artifact_uploads
when
  old.id is not new.id or old.principal is not new.principal
  or old.begin_rpc_request_id is not new.begin_rpc_request_id
  or old.console_session_id is not new.console_session_id or old.run_id is not new.run_id
  or old.workspace_id is not new.workspace_id or old.kind is not new.kind
  or old.media_type is not new.media_type or old.declared_size is not new.declared_size
  or old.declared_sha256 is not new.declared_sha256 or old.temp_object_key is not new.temp_object_key
  or old.chunk_size is not new.chunk_size or old.created_at is not new.created_at
begin select raise(abort, 'artifact upload authority and declaration are immutable'); end;

create trigger artifact_uploads_validate_progress before update on artifact_uploads
when
  new.generation < old.generation or new.committed_offset < old.committed_offset
  or (old.status in ('committed', 'aborted', 'expired', 'failed') and (
    new.status is not old.status or new.generation is not old.generation
    or new.committed_offset is not old.committed_offset or new.artifact_id is not old.artifact_id
  ))
begin select raise(abort, 'artifact upload progress or terminal state is invalid'); end;
create trigger artifact_uploads_are_not_deleted before delete on artifact_uploads
begin select raise(abort, 'artifact uploads are durable staging lineage'); end;

create trigger agent_turn_checkpoints_validate_references
before insert on agent_turn_checkpoints
when
  exists (
    select 1 from json_each(new.context_references_json) as reference
    where
      reference.type <> 'text'
      or not exists (
        select 1 from agent_turns
        inner join agent_sessions on agent_turns.session_id = agent_sessions.id
        where
          agent_turns.id = new.turn_id
          and agent_sessions.context_snapshot_id = cast(reference.value as text)
      )
  )
  or exists (
    select 1 from json_each(new.entry_references_json) as reference
    where
      reference.type <> 'text'
      or not exists (
        select 1 from console_entries
        where console_entries.id = cast(reference.value as text)
      )
  )
  or exists (
    select 1 from json_each(new.tool_call_references_json) as reference
    where
      reference.type <> 'text'
      or not exists (
        select 1 from tool_calls
        where
          tool_calls.id = cast(reference.value as text) and tool_calls.record_version = 2
          and tool_calls.turn_id = new.turn_id and tool_calls.status in ('tool_succeeded', 'tool_failed')
      )
  )
  or exists (
    select 1 from json_each(new.artifact_references_json) as reference
    where
      reference.type <> 'text'
      or not exists (
        select 1 from artifacts
        inner join agent_turns on artifacts.run_id = agent_turns.run_id
        where artifacts.id = cast(reference.value as text) and agent_turns.id = new.turn_id
      )
  )
begin
  select raise(abort, 'agent turn checkpoint contains non-authoritative references');
end;

create table rpc_audit_entries (
  id text primary key not null check (
    length(id) = 36 and id = lower(id) and substr(id, 9, 1) = '-'
    and substr(id, 14, 1) = '-' and substr(id, 15, 1) = '7'
    and substr(id, 19, 1) = '-' and substr(id, 20, 1) glob '[89ab]'
    and substr(id, 24, 1) = '-' and length(replace(id, '-', '')) = 32
    and replace(id, '-', '') not glob '*[^0-9a-f]*'
  ),
  record_version integer not null default 1 check (record_version = 1),
  rpc_request_id integer references rpc_requests (id) on delete restrict,
  principal text not null check (length(principal) between 1 and 512),
  transport text not null check (transport in ('embedded', 'loopback', 'grpc_in_process', 'unix', 'tls')),
  service text not null check (length(service) between 1 and 256),
  method text not null check (length(method) between 1 and 256),
  target_kind text check (target_kind is null or length(target_kind) between 1 and 128),
  target_id text check (target_id is null or length(target_id) between 1 and 512),
  authorization text not null check (authorization in ('allowed', 'denied')),
  peer_json text not null default '{}' check (json_valid(peer_json) and length(cast(peer_json as blob)) <= 4096),
  status_code text not null check (
    length(status_code) between 1 and 128 and status_code = lower(status_code)
    and status_code not glob '*[^a-z0-9_.-]*'
  ),
  deadline_class text check (deadline_class in ('none', 'client', 'server')),
  cancellation_class text check (cancellation_class in ('none', 'pre_commit', 'post_commit')),
  stream_termination text check (
    stream_termination in ('completed', 'cancelled', 'deadline_exceeded', 'resource_exhausted', 'transport_closed')
  ),
  created_at integer not null
);

create trigger rpc_audit_entries_are_immutable before update on rpc_audit_entries
begin select raise(abort, 'RPC audit entries are immutable'); end;
create trigger rpc_audit_entries_are_not_deleted before delete on rpc_audit_entries
begin select raise(abort, 'RPC audit entries are durable audit'); end;

pragma defer_foreign_keys = off;
