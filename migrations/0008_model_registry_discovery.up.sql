-- Centurion-owned capability trust and bounded discovery evidence.
create table model_registry_entries (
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
    length(seed_digest) = 64
    and seed_digest = lower(seed_digest)
    and seed_digest not glob '*[^0-9a-f]*'
  ),
  created_at integer not null,
  retired_at integer,
  unique (registry_generation, provider, model),
  check (
    (status = 'active' and retired_at is null)
    or (status = 'retired' and retired_at is not null)
  )
);

create index model_registry_entries_active_order_idx
on model_registry_entries (registry_generation, priority, provider, model)
where status = 'active';

create trigger model_registry_entries_frozen_fields_are_immutable
before update on model_registry_entries
when
  old.id is not new.id
  or old.provider is not new.provider
  or old.model is not new.model
  or old.registry_generation is not new.registry_generation
  or old.entry_version is not new.entry_version
  or old.endpoint_adapter is not new.endpoint_adapter
  or old.streaming_chat is not new.streaming_chat
  or old.tool_calls is not new.tool_calls
  or old.structured_output is not new.structured_output
  or old.context_limit is not new.context_limit
  or old.output_limit is not new.output_limit
  or old.priority is not new.priority
  or old.seed_digest is not new.seed_digest
  or old.created_at is not new.created_at
  or old.status = 'retired'
  or (old.status = 'active' and new.status = 'active' and new.retired_at is not null)
begin
  select raise(abort, 'model registry seed provenance is immutable');
end;

create trigger model_registry_entries_are_not_deleted
before delete on model_registry_entries
begin
  select raise(abort, 'model registry entries are durable provenance');
end;

create table model_discovery_snapshots (
  id text primary key not null,
  source text not null check (source in ('startup', 'manual')),
  principal text check (principal is null or length(principal) between 1 and 512),
  request_id text check (request_id is null or length(request_id) = 36),
  status text not null check (status in ('running', 'succeeded', 'failed')),
  failure_class text check (
    failure_class is null
    or (
      length(failure_class) between 1 and 128
      and failure_class = lower(failure_class)
      and failure_class not glob '*[^a-z0-9_.-]*'
    )
  ),
  catalog_digest text check (
    catalog_digest is null
    or (
      length(catalog_digest) = 64
      and catalog_digest = lower(catalog_digest)
      and catalog_digest not glob '*[^0-9a-f]*'
    )
  ),
  discovered_count integer not null default 0 check (discovered_count between 0 and 10000),
  qualified_count integer not null default 0 check (qualified_count between 0 and discovered_count),
  unqualified_count integer not null default 0 check (unqualified_count between 0 and discovered_count),
  started_at integer not null,
  completed_at integer,
  unique (principal, request_id),
  check (
    (source = 'startup' and principal is null and request_id is null)
    or (source = 'manual' and principal is not null and request_id is not null)
  ),
  check (qualified_count + unqualified_count = discovered_count),
  check (
    (status = 'running' and failure_class is null and catalog_digest is null and completed_at is null)
    or (
      status = 'succeeded'
      and failure_class is null
      and catalog_digest is not null
      and completed_at is not null
    )
    or (
      status = 'failed'
      and failure_class is not null
      and catalog_digest is null
      and discovered_count = 0
      and completed_at is not null
    )
  )
);

create trigger model_discovery_snapshots_are_immutable
before update on model_discovery_snapshots
begin
  select raise(abort, 'model discovery snapshots are immutable');
end;

create trigger model_discovery_snapshots_are_not_deleted
before delete on model_discovery_snapshots
begin
  select raise(abort, 'model discovery snapshots are durable audit');
end;

create table model_discovery_entries (
  snapshot_id text not null references model_discovery_snapshots (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  provider text not null check (length(provider) between 1 and 128),
  model text not null check (length(model) between 1 and 256),
  qualification_status text not null check (qualification_status in ('qualified', 'unqualified')),
  qualification_reason text not null check (
    length(qualification_reason) between 1 and 128
    and qualification_reason = lower(qualification_reason)
    and qualification_reason not glob '*[^a-z0-9_.-]*'
  ),
  primary key (snapshot_id, ordinal),
  unique (snapshot_id, provider, model)
);

create trigger model_discovery_entries_require_successful_snapshot
before insert on model_discovery_entries
when
  not exists (
    select 1 from model_discovery_snapshots
    where model_discovery_snapshots.id = new.snapshot_id and model_discovery_snapshots.status = 'succeeded'
  )
begin
  select raise(abort, 'discovery entries require a successful snapshot');
end;

create trigger model_discovery_entries_are_not_updated
before update on model_discovery_entries
begin
  select raise(abort, 'model discovery entries are immutable');
end;

create trigger model_discovery_entries_are_not_deleted
before delete on model_discovery_entries
begin
  select raise(abort, 'model discovery entries are immutable');
end;

create table model_route_generations (
  id text primary key not null,
  snapshot_id text not null unique references model_discovery_snapshots (id) on delete restrict,
  registry_generation text not null check (length(registry_generation) between 1 and 128),
  qualification_version text not null check (length(qualification_version) between 1 and 128),
  qualification_set_digest text not null check (
    length(qualification_set_digest) = 64
    and qualification_set_digest = lower(qualification_set_digest)
    and qualification_set_digest not glob '*[^0-9a-f]*'
  ),
  active integer not null check (active in (0, 1)),
  created_at integer not null,
  activated_at integer,
  check ((active = 1 and activated_at is not null) or (active = 0))
);

create unique index model_route_generations_single_active_idx
on model_route_generations (active)
where active = 1;

create trigger model_route_generations_require_successful_snapshot
before insert on model_route_generations
when
  not exists (
    select 1
    from model_discovery_snapshots
    where
      model_discovery_snapshots.id = new.snapshot_id
      and model_discovery_snapshots.status = 'succeeded'
  )
begin
  select raise(abort, 'route generations require a successful snapshot');
end;

create trigger model_route_generations_frozen_fields_are_immutable
before update on model_route_generations
when
  old.id is not new.id
  or old.snapshot_id is not new.snapshot_id
  or old.registry_generation is not new.registry_generation
  or old.qualification_version is not new.qualification_version
  or old.qualification_set_digest is not new.qualification_set_digest
  or old.created_at is not new.created_at
  or old.activated_at is not new.activated_at
  or old.active = 0
  or new.active <> 0
begin
  select raise(abort, 'route generation provenance is immutable');
end;

create trigger model_route_generations_are_not_deleted
before delete on model_route_generations
begin
  select raise(abort, 'model route generations are durable audit');
end;

create table model_qualified_routes (
  generation_id text not null references model_route_generations (id) on delete restrict,
  ordinal integer not null check (ordinal > 0),
  registry_entry_id text not null references model_registry_entries (id) on delete restrict,
  discovery_entry_ordinal integer not null,
  provider text not null check (length(provider) between 1 and 128),
  model text not null check (length(model) between 1 and 256),
  endpoint_adapter text not null check (length(endpoint_adapter) between 1 and 128),
  qualification_hash text not null check (
    length(qualification_hash) = 64
    and qualification_hash = lower(qualification_hash)
    and qualification_hash not glob '*[^0-9a-f]*'
  ),
  primary key (generation_id, ordinal),
  unique (generation_id, provider, model)
);

create trigger model_qualified_routes_validate_provenance
before insert on model_qualified_routes
when
  not exists (
    select 1
    from model_route_generations as generations
    inner join model_discovery_entries as discovery
      on
        generations.snapshot_id = discovery.snapshot_id
        and discovery.ordinal = new.discovery_entry_ordinal
    inner join model_registry_entries as registry
      on
        registry.id = new.registry_entry_id
        and generations.registry_generation = registry.registry_generation
    where
      generations.id = new.generation_id
      and discovery.qualification_status = 'qualified'
      and discovery.provider = new.provider
      and discovery.model = new.model
      and registry.provider = new.provider
      and registry.model = new.model
      and registry.endpoint_adapter = new.endpoint_adapter
      and registry.status = 'active'
  )
begin
  select raise(abort, 'qualified route provenance does not match discovery and registry');
end;

create trigger model_qualified_routes_are_not_updated
before update on model_qualified_routes
begin
  select raise(abort, 'qualified routes are immutable');
end;

create trigger model_qualified_routes_are_not_deleted
before delete on model_qualified_routes
begin
  select raise(abort, 'qualified routes are immutable');
end;

alter table model_attempts add column registry_entry_version text;
alter table model_attempts add column registry_generation text;
alter table model_attempts add column discovery_snapshot_id text references model_discovery_snapshots (id) on delete restrict;
alter table model_attempts add column qualification_hash text;

drop trigger model_attempts_frozen_fields_are_immutable;

create trigger model_attempts_validate_qualified_provenance
before insert on model_attempts
when
  (new.registry_entry_version is null) <> (new.registry_generation is null)
  or (new.registry_entry_version is null) <> (new.discovery_snapshot_id is null)
  or (new.registry_entry_version is null) <> (new.qualification_hash is null)
  or (
    new.qualification_hash is not null
    and not exists (
      select 1
      from model_qualified_routes as routes
      inner join model_route_generations as generations on routes.generation_id = generations.id
      inner join model_registry_entries as registry on routes.registry_entry_id = registry.id
      where
        routes.provider = new.provider
        and routes.model = new.model
        and routes.endpoint_adapter = new.endpoint_adapter
        and routes.qualification_hash = new.qualification_hash
        and generations.snapshot_id = new.discovery_snapshot_id
        and registry.registry_generation = new.registry_generation
        and registry.entry_version = new.registry_entry_version
    )
  )
begin
  select raise(abort, 'model attempt qualified provenance is invalid');
end;

create trigger model_attempts_frozen_fields_are_immutable
before update on model_attempts
when
  old.id is not new.id
  or old.session_id is not new.session_id
  or old.ordinal is not new.ordinal
  or old.provider is not new.provider
  or old.model is not new.model
  or old.endpoint_adapter is not new.endpoint_adapter
  or old.routing_reason is not new.routing_reason
  or old.registry_entry_version is not new.registry_entry_version
  or old.registry_generation is not new.registry_generation
  or old.discovery_snapshot_id is not new.discovery_snapshot_id
  or old.qualification_hash is not new.qualification_hash
  or old.started_at is not new.started_at
begin
  select raise(abort, 'model attempt lineage, route, provenance, ordinal, and reason are immutable');
end;
