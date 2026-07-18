pragma defer_foreign_keys = on;

drop trigger model_qualified_routes_validate_provenance;
drop trigger model_attempts_frozen_fields_are_immutable;
drop trigger model_attempts_validate_qualified_provenance;
drop trigger model_registry_entries_are_not_deleted;
drop trigger model_registry_entries_frozen_fields_are_immutable;
drop index model_registry_entries_active_order_idx;

create table model_registry_entries_0015 (
  id text primary key not null,
  provider text not null check (length(provider) between 1 and 128),
  model text not null check (length(model) between 1 and 256),
  registry_generation text not null check (length(registry_generation) between 1 and 128),
  entry_version text not null check (length(entry_version) between 1 and 128),
  endpoint_adapter text not null check (length(endpoint_adapter) between 1 and 128),
  streaming_chat integer not null check (streaming_chat in (0, 1)),
  tool_calls integer not null check (tool_calls in (0, 1)),
  structured_output integer not null check (structured_output in (0, 1)),
  streaming_review text not null check (streaming_review in ('not_reviewed', 'supported', 'unsupported')),
  tool_calls_review text not null check (tool_calls_review in ('not_reviewed', 'supported', 'unsupported')),
  structured_output_review text not null check (structured_output_review in ('not_reviewed', 'supported', 'unsupported')),
  context_limit integer check (context_limit between 1 and 104857600),
  output_limit integer check (output_limit between 1 and 104857600),
  priority integer not null check (priority between 0 and 1000000),
  status text not null check (status in ('active', 'retired')),
  chat_support_status text not null check (chat_support_status in ('supported', 'unsupported')),
  interaction_mode text not null check (interaction_mode in ('text_chat', 'image')),
  model_family text not null check (length(model_family) between 1 and 128),
  support_reason text not null check (
    length(support_reason) between 1 and 128
    and support_reason = lower(support_reason)
    and support_reason not glob '*[^a-z0-9_.-]*'
  ),
  seed_digest text not null check (
    length(seed_digest) = 64 and seed_digest = lower(seed_digest)
    and seed_digest not glob '*[^0-9a-f]*'
  ),
  created_at integer not null,
  retired_at integer,
  unique (registry_generation, provider, model),
  check (streaming_chat = (streaming_review = 'supported')),
  check (tool_calls = (tool_calls_review = 'supported')),
  check (structured_output = (structured_output_review = 'supported')),
  check ((status = 'active' and retired_at is null) or (status = 'retired' and retired_at is not null))
);

insert into model_registry_entries_0015 (
  id, provider, model, registry_generation, entry_version, endpoint_adapter,
  streaming_chat, tool_calls, structured_output,
  streaming_review, tool_calls_review, structured_output_review,
  context_limit, output_limit,
  priority, status, chat_support_status, interaction_mode, model_family,
  support_reason, seed_digest, created_at, retired_at
)
select
  id,
  provider,
  model,
  registry_generation,
  entry_version,
  endpoint_adapter,
  streaming_chat,
  tool_calls,
  structured_output,
  case when streaming_chat = 1 then 'supported' else 'not_reviewed' end as streaming_review,
  case when tool_calls = 1 then 'supported' else 'not_reviewed' end as tool_calls_review,
  case when structured_output = 1 then 'supported' else 'not_reviewed' end as structured_output_review,
  context_limit,
  output_limit,
  priority,
  status,
  'supported' as chat_support_status,
  'text_chat' as interaction_mode,
  substr(model, 1, 128) as model_family,
  'reviewed_legacy' as support_reason,
  seed_digest,
  created_at,
  retired_at
from model_registry_entries;

drop table model_registry_entries;
alter table model_registry_entries_0015 rename to model_registry_entries;

create index model_registry_entries_active_order_idx
on model_registry_entries (registry_generation, priority, provider, model)
where status = 'active';

create unique index model_registry_entries_one_active_identity_idx
on model_registry_entries (provider, model)
where status = 'active';

create trigger model_registry_entries_frozen_fields_are_immutable
before update on model_registry_entries
when
  old.id is not new.id or old.provider is not new.provider or old.model is not new.model
  or old.registry_generation is not new.registry_generation or old.entry_version is not new.entry_version
  or old.endpoint_adapter is not new.endpoint_adapter or old.streaming_chat is not new.streaming_chat
  or old.tool_calls is not new.tool_calls or old.structured_output is not new.structured_output
  or old.streaming_review is not new.streaming_review or old.tool_calls_review is not new.tool_calls_review
  or old.structured_output_review is not new.structured_output_review
  or old.context_limit is not new.context_limit or old.output_limit is not new.output_limit
  or old.priority is not new.priority or old.chat_support_status is not new.chat_support_status
  or old.interaction_mode is not new.interaction_mode or old.model_family is not new.model_family
  or old.support_reason is not new.support_reason or old.seed_digest is not new.seed_digest
  or old.created_at is not new.created_at or old.status = 'retired'
  or (old.status = 'active' and new.status = 'active' and new.retired_at is not null)
begin
  select raise(abort, 'model registry seed provenance is immutable');
end;

create trigger model_registry_entries_are_not_deleted
before delete on model_registry_entries
begin
  select raise(abort, 'model registry entries are durable provenance');
end;

create trigger model_qualified_routes_validate_provenance
before insert on model_qualified_routes
when
  not exists (
    select 1 from model_route_generations as generations
    inner join model_discovery_entries as discovery
      on generations.snapshot_id = discovery.snapshot_id and discovery.ordinal = new.discovery_entry_ordinal
    inner join model_registry_entries as registry
      on registry.id = new.registry_entry_id and generations.registry_generation = registry.registry_generation
    where
      generations.id = new.generation_id and discovery.qualification_status = 'qualified'
      and discovery.provider = new.provider and discovery.model = new.model
      and registry.provider = new.provider and registry.model = new.model
      and registry.endpoint_adapter = new.endpoint_adapter and registry.status = 'active'
      and registry.chat_support_status = 'supported' and registry.interaction_mode = 'text_chat'
  )
begin
  select raise(abort, 'qualified route provenance does not match discovery and registry');
end;

create table console_model_selections (
  id text primary key not null,
  console_session_id text not null references console_sessions (id) on delete restrict,
  revision integer not null check (revision > 0),
  mode text not null check (mode in ('auto', 'pinned')),
  provider text check (provider is null or length(provider) between 1 and 128),
  model text check (model is null or length(model) between 1 and 256),
  selected_registry_entry_id text references model_registry_entries (id) on delete restrict,
  principal text not null check (length(principal) between 1 and 512),
  rpc_request_id integer references rpc_requests (id) on delete restrict,
  created_at integer not null,
  unique (console_session_id, revision),
  unique (console_session_id, id),
  check (
    (mode = 'auto' and provider is null and model is null and selected_registry_entry_id is null)
    or (mode = 'pinned' and provider is not null and model is not null and selected_registry_entry_id is not null)
  )
);

insert into console_model_selections (
  id, console_session_id, revision, mode, provider, model,
  selected_registry_entry_id, principal, rpc_request_id, created_at
)
select
  id,
  id as console_session_id,
  1 as revision,
  'auto' as mode,
  null as provider,
  null as model,
  null as selected_registry_entry_id,
  owner_principal,
  null as rpc_request_id,
  created_at
from console_sessions;

create trigger console_model_selections_require_owner
before insert on console_model_selections
when
  not exists (
    select 1 from console_sessions
    where console_sessions.id = new.console_session_id and console_sessions.owner_principal = new.principal
  )
  or (
    new.rpc_request_id is not null and not exists (
      select 1 from rpc_requests
      where rpc_requests.id = new.rpc_request_id and rpc_requests.principal = new.principal
    )
  )
begin
  select raise(abort, 'console model selection owner lineage is invalid');
end;

create trigger console_model_selections_require_next_revision
before insert on console_model_selections
when
  new.revision <> coalesce((
    select max(console_model_selections.revision) + 1 from console_model_selections
    where console_model_selections.console_session_id = new.console_session_id
  ), 1)
begin
  select raise(abort, 'console model selection revision must be next');
end;

create trigger console_model_selections_validate_pin
before insert on console_model_selections
when
  new.mode = 'pinned' and not exists (
    select 1
    from model_registry_entries
    where
      model_registry_entries.id = new.selected_registry_entry_id
      and model_registry_entries.provider = new.provider
      and model_registry_entries.model = new.model
      and model_registry_entries.status = 'active'
      and model_registry_entries.chat_support_status = 'supported' and model_registry_entries.interaction_mode = 'text_chat'
  )
begin
  select raise(abort, 'console model selection is not selectable');
end;

create trigger console_model_selections_are_immutable
before update on console_model_selections
begin
  select raise(abort, 'console model selections are append-only');
end;

create trigger console_model_selections_are_not_deleted
before delete on console_model_selections
begin
  select raise(abort, 'console model selections are durable audit');
end;

create table console_turn_routing_snapshots (
  id text primary key not null,
  turn_id text not null unique references console_turns (id) on delete restrict,
  selection_id text not null,
  selection_revision integer not null,
  selection_mode text not null check (selection_mode in ('auto', 'pinned')),
  route_generation_id text not null references model_route_generations (id) on delete restrict,
  routing_policy_version text not null check (length(routing_policy_version) between 1 and 128),
  candidate_set_digest text not null check (
    length(candidate_set_digest) = 64 and candidate_set_digest = lower(candidate_set_digest)
    and candidate_set_digest not glob '*[^0-9a-f]*'
  ),
  candidate_count integer not null check (candidate_count > 0 and candidate_count <= 10000),
  created_at integer not null,
  check (selection_mode <> 'pinned' or candidate_count = 1)
);

create trigger console_turn_routing_snapshots_validate_lineage
before insert on console_turn_routing_snapshots
when
  not exists (
    select 1 from console_turns
    inner join console_model_selections on console_turns.console_session_id = console_model_selections.console_session_id
    where
      console_turns.id = new.turn_id and console_model_selections.id = new.selection_id
      and console_model_selections.revision = new.selection_revision
      and console_model_selections.mode = new.selection_mode
  )
  or not exists (
    select 1 from model_route_generations
    where
      model_route_generations.id = new.route_generation_id
      and model_route_generations.active = 1
  )
begin
  select raise(abort, 'turn routing snapshot selection or active-generation lineage is invalid');
end;

create trigger console_turn_routing_snapshots_are_immutable
before update on console_turn_routing_snapshots
begin select raise(abort, 'turn routing snapshots are immutable'); end;
create trigger console_turn_routing_snapshots_are_not_deleted
before delete on console_turn_routing_snapshots
begin select raise(abort, 'turn routing snapshots are durable audit'); end;

create table console_turn_route_candidates (
  routing_snapshot_id text not null references console_turn_routing_snapshots (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  qualified_route_generation_id text not null,
  qualified_route_ordinal integer not null check (qualified_route_ordinal > 0),
  registry_entry_id text not null references model_registry_entries (id) on delete restrict,
  provider text not null check (length(provider) between 1 and 128),
  model text not null check (length(model) between 1 and 256),
  endpoint_adapter text not null check (length(endpoint_adapter) between 1 and 128),
  registry_entry_version text not null check (length(registry_entry_version) between 1 and 128),
  registry_generation text not null check (length(registry_generation) between 1 and 128),
  discovery_snapshot_id text not null references model_discovery_snapshots (id) on delete restrict,
  qualification_hash text not null check (
    length(qualification_hash) = 64 and qualification_hash = lower(qualification_hash)
    and qualification_hash not glob '*[^0-9a-f]*'
  ),
  primary key (routing_snapshot_id, ordinal),
  unique (routing_snapshot_id, provider, model),
  foreign key (qualified_route_generation_id, qualified_route_ordinal)
  references model_qualified_routes (generation_id, ordinal) on delete restrict
);

create trigger console_turn_route_candidates_validate_provenance
before insert on console_turn_route_candidates
when
  new.ordinal > (
    select console_turn_routing_snapshots.candidate_count from console_turn_routing_snapshots
    where console_turn_routing_snapshots.id = new.routing_snapshot_id
  )
  or not exists (
    select 1 from console_turn_routing_snapshots as snapshots
    inner join model_qualified_routes as routes
      on routes.generation_id = new.qualified_route_generation_id and routes.ordinal = new.qualified_route_ordinal
    inner join model_route_generations as generations on routes.generation_id = generations.id
    inner join model_registry_entries as registry on routes.registry_entry_id = registry.id
    where
      snapshots.id = new.routing_snapshot_id and snapshots.route_generation_id = routes.generation_id
      and routes.registry_entry_id = new.registry_entry_id and routes.provider = new.provider
      and routes.model = new.model and routes.endpoint_adapter = new.endpoint_adapter
      and routes.qualification_hash = new.qualification_hash
      and generations.snapshot_id = new.discovery_snapshot_id and generations.active = 1
      and registry.entry_version = new.registry_entry_version
      and registry.registry_generation = new.registry_generation
      and registry.registry_generation = generations.registry_generation
      and registry.status = 'active' and registry.chat_support_status = 'supported'
      and registry.interaction_mode = 'text_chat'
  )
begin
  select raise(abort, 'turn route candidate provenance is invalid');
end;

create trigger console_turn_route_candidates_validate_pin
before insert on console_turn_route_candidates
when
  exists (
    select 1 from console_turn_routing_snapshots as snapshots
    inner join console_model_selections as selections on snapshots.selection_id = selections.id
    where
      snapshots.id = new.routing_snapshot_id and snapshots.selection_mode = 'pinned'
      and (selections.provider <> new.provider or selections.model <> new.model)
  )
begin
  select raise(abort, 'pinned candidate does not match the selected exact identity');
end;

create trigger console_turn_route_candidates_are_immutable
before update on console_turn_route_candidates
begin select raise(abort, 'turn route candidates are immutable'); end;
create trigger console_turn_route_candidates_are_not_deleted
before delete on console_turn_route_candidates
begin select raise(abort, 'turn route candidates are immutable'); end;

create table model_catalog_revisions (
  sequence integer primary key autoincrement,
  source_kind text not null check (source_kind in ('manifest_reconciled', 'refresh_succeeded', 'refresh_failed')),
  registry_generation text not null check (length(registry_generation) between 1 and 128),
  discovery_snapshot_id text references model_discovery_snapshots (id) on delete restrict,
  route_generation_id text references model_route_generations (id) on delete restrict,
  readiness_state text not null check (
    length(readiness_state) between 1 and 128 and readiness_state = lower(readiness_state)
    and readiness_state not glob '*[^a-z0-9_.-]*'
  ),
  reason text not null check (
    length(reason) between 1 and 128 and reason = lower(reason)
    and reason not glob '*[^a-z0-9_.-]*'
  ),
  created_at integer not null,
  check (
    (source_kind = 'manifest_reconciled' and discovery_snapshot_id is null and route_generation_id is null)
    or (source_kind = 'refresh_succeeded' and discovery_snapshot_id is not null and route_generation_id is not null)
    or (source_kind = 'refresh_failed' and discovery_snapshot_id is not null and route_generation_id is null)
  )
);

create trigger model_catalog_revisions_are_immutable
before update on model_catalog_revisions
begin select raise(abort, 'model catalog revisions are immutable'); end;
create trigger model_catalog_revisions_are_not_deleted
before delete on model_catalog_revisions
begin select raise(abort, 'model catalog revisions are durable audit'); end;

alter table model_attempts add column turn_routing_snapshot_id text references console_turn_routing_snapshots (
  id
) on delete restrict;
alter table model_attempts add column turn_route_candidate_ordinal integer;

create trigger model_attempts_validate_qualified_provenance
before insert on model_attempts
when
  (new.registry_entry_version is null) <> (new.registry_generation is null)
  or (new.registry_entry_version is null) <> (new.discovery_snapshot_id is null)
  or (new.registry_entry_version is null) <> (new.qualification_hash is null)
  or (new.turn_routing_snapshot_id is null) <> (new.turn_route_candidate_ordinal is null)
  or (new.turn_routing_snapshot_id is not null and not exists (
    select 1 from console_turn_route_candidates as candidates
    where
      candidates.routing_snapshot_id = new.turn_routing_snapshot_id
      and candidates.ordinal = new.turn_route_candidate_ordinal
      and candidates.provider = new.provider and candidates.model = new.model
      and candidates.endpoint_adapter = new.endpoint_adapter
      and candidates.registry_entry_version = new.registry_entry_version
      and candidates.registry_generation = new.registry_generation
      and candidates.discovery_snapshot_id = new.discovery_snapshot_id
      and candidates.qualification_hash = new.qualification_hash
  ))
  or (new.qualification_hash is not null and new.turn_routing_snapshot_id is null and not exists (
    select 1 from model_qualified_routes as routes
    inner join model_route_generations as generations on routes.generation_id = generations.id
    inner join model_registry_entries as registry on routes.registry_entry_id = registry.id
    where
      routes.provider = new.provider and routes.model = new.model
      and routes.endpoint_adapter = new.endpoint_adapter and routes.qualification_hash = new.qualification_hash
      and generations.snapshot_id = new.discovery_snapshot_id
      and registry.registry_generation = new.registry_generation
      and registry.entry_version = new.registry_entry_version
  ))
begin
  select raise(abort, 'model attempt qualified provenance is invalid');
end;

create trigger model_attempts_frozen_fields_are_immutable
before update on model_attempts
when
  old.id is not new.id or old.session_id is not new.session_id or old.ordinal is not new.ordinal
  or old.provider is not new.provider or old.model is not new.model
  or old.endpoint_adapter is not new.endpoint_adapter or old.routing_reason is not new.routing_reason
  or old.registry_entry_version is not new.registry_entry_version
  or old.registry_generation is not new.registry_generation
  or old.discovery_snapshot_id is not new.discovery_snapshot_id
  or old.qualification_hash is not new.qualification_hash
  or old.turn_routing_snapshot_id is not new.turn_routing_snapshot_id
  or old.turn_route_candidate_ordinal is not new.turn_route_candidate_ordinal
  or old.started_at is not new.started_at
begin
  select raise(abort, 'model attempt lineage, route, provenance, ordinal, and reason are immutable');
end;

pragma defer_foreign_keys = off;
