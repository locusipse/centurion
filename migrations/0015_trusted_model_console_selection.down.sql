pragma defer_foreign_keys = on;

drop trigger model_attempts_frozen_fields_are_immutable;
drop trigger model_attempts_validate_qualified_provenance;
alter table model_attempts drop column turn_route_candidate_ordinal;
alter table model_attempts drop column turn_routing_snapshot_id;

create trigger model_attempts_validate_qualified_provenance
before insert on model_attempts
when
  (new.registry_entry_version is null) <> (new.registry_generation is null)
  or (new.registry_entry_version is null) <> (new.discovery_snapshot_id is null)
  or (new.registry_entry_version is null) <> (new.qualification_hash is null)
  or (new.qualification_hash is not null and not exists (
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
begin select raise(abort, 'model attempt qualified provenance is invalid'); end;

create trigger model_attempts_frozen_fields_are_immutable
before update on model_attempts
when
  old.id is not new.id or old.session_id is not new.session_id or old.ordinal is not new.ordinal
  or old.provider is not new.provider or old.model is not new.model
  or old.endpoint_adapter is not new.endpoint_adapter or old.routing_reason is not new.routing_reason
  or old.registry_entry_version is not new.registry_entry_version
  or old.registry_generation is not new.registry_generation
  or old.discovery_snapshot_id is not new.discovery_snapshot_id
  or old.qualification_hash is not new.qualification_hash or old.started_at is not new.started_at
begin select raise(abort, 'model attempt lineage, route, provenance, ordinal, and reason are immutable'); end;

drop trigger model_catalog_revisions_are_not_deleted;
drop trigger model_catalog_revisions_are_immutable;
drop table model_catalog_revisions;
drop trigger console_turn_route_candidates_are_not_deleted;
drop trigger console_turn_route_candidates_are_immutable;
drop trigger console_turn_route_candidates_validate_pin;
drop trigger console_turn_route_candidates_validate_provenance;
drop table console_turn_route_candidates;
drop trigger console_turn_routing_snapshots_are_not_deleted;
drop trigger console_turn_routing_snapshots_are_immutable;
drop trigger console_turn_routing_snapshots_validate_lineage;
drop table console_turn_routing_snapshots;
drop trigger console_model_selections_are_not_deleted;
drop trigger console_model_selections_are_immutable;
drop trigger console_model_selections_validate_pin;
drop trigger console_model_selections_require_next_revision;
drop trigger console_model_selections_require_owner;
drop table console_model_selections;

drop trigger model_qualified_routes_validate_provenance;
drop trigger model_attempts_frozen_fields_are_immutable;
drop trigger model_attempts_validate_qualified_provenance;
drop trigger model_registry_entries_are_not_deleted;
drop trigger model_registry_entries_frozen_fields_are_immutable;
drop index model_registry_entries_one_active_identity_idx;
drop index model_registry_entries_active_order_idx;

create table model_registry_entries_0014 (
  id text primary key not null,
  provider text not null check (length(provider) between 1 and 128),
  model text not null check (length(model) between 1 and 256),
  registry_generation text not null check (length(registry_generation) between 1 and 128),
  entry_version text not null check (length(entry_version) between 1 and 128),
  endpoint_adapter text not null check (length(endpoint_adapter) between 1 and 128),
  streaming_chat integer not null check (streaming_chat in (0, 1)),
  tool_calls integer not null check (tool_calls in (0, 1)),
  structured_output integer not null check (structured_output in (0, 1)),
  context_limit integer check (context_limit between 1 and 104857600),
  output_limit integer check (output_limit between 1 and 104857600),
  priority integer not null check (priority between 0 and 1000000),
  status text not null check (status in ('active', 'retired')),
  seed_digest text not null check (
    length(seed_digest) = 64 and seed_digest = lower(seed_digest)
    and seed_digest not glob '*[^0-9a-f]*'
  ),
  created_at integer not null,
  retired_at integer,
  unique (registry_generation, provider, model),
  check ((status = 'active' and retired_at is null) or (status = 'retired' and retired_at is not null))
);

insert into model_registry_entries_0014 (
  id, provider, model, registry_generation, entry_version, endpoint_adapter,
  streaming_chat, tool_calls, structured_output, context_limit, output_limit,
  priority, status, seed_digest, created_at, retired_at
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
  context_limit,
  output_limit,
  priority,
  status,
  seed_digest,
  created_at,
  retired_at
from model_registry_entries;

drop table model_registry_entries;
alter table model_registry_entries_0014 rename to model_registry_entries;
create index model_registry_entries_active_order_idx
on model_registry_entries (registry_generation, priority, provider, model)
where status = 'active';

create trigger model_registry_entries_frozen_fields_are_immutable
before update on model_registry_entries
when
  old.id is not new.id or old.provider is not new.provider or old.model is not new.model
  or old.registry_generation is not new.registry_generation or old.entry_version is not new.entry_version
  or old.endpoint_adapter is not new.endpoint_adapter or old.streaming_chat is not new.streaming_chat
  or old.tool_calls is not new.tool_calls or old.structured_output is not new.structured_output
  or old.context_limit is not new.context_limit or old.output_limit is not new.output_limit
  or old.priority is not new.priority or old.seed_digest is not new.seed_digest
  or old.created_at is not new.created_at or old.status = 'retired'
  or (old.status = 'active' and new.status = 'active' and new.retired_at is not null)
begin select raise(abort, 'model registry seed provenance is immutable'); end;
create trigger model_registry_entries_are_not_deleted
before delete on model_registry_entries
begin select raise(abort, 'model registry entries are durable provenance'); end;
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
  )
begin select raise(abort, 'qualified route provenance does not match discovery and registry'); end;

create trigger model_attempts_validate_qualified_provenance
before insert on model_attempts
when
  (new.registry_entry_version is null) <> (new.registry_generation is null)
  or (new.registry_entry_version is null) <> (new.discovery_snapshot_id is null)
  or (new.registry_entry_version is null) <> (new.qualification_hash is null)
  or (new.qualification_hash is not null and not exists (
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
begin select raise(abort, 'model attempt qualified provenance is invalid'); end;

create trigger model_attempts_frozen_fields_are_immutable
before update on model_attempts
when
  old.id is not new.id or old.session_id is not new.session_id or old.ordinal is not new.ordinal
  or old.provider is not new.provider or old.model is not new.model
  or old.endpoint_adapter is not new.endpoint_adapter or old.routing_reason is not new.routing_reason
  or old.registry_entry_version is not new.registry_entry_version
  or old.registry_generation is not new.registry_generation
  or old.discovery_snapshot_id is not new.discovery_snapshot_id
  or old.qualification_hash is not new.qualification_hash or old.started_at is not new.started_at
begin select raise(abort, 'model attempt lineage, route, provenance, ordinal, and reason are immutable'); end;

pragma defer_foreign_keys = off;
