drop trigger model_attempts_frozen_fields_are_immutable;
drop trigger model_attempts_validate_qualified_provenance;

alter table model_attempts drop column qualification_hash;
alter table model_attempts drop column discovery_snapshot_id;
alter table model_attempts drop column registry_generation;
alter table model_attempts drop column registry_entry_version;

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
  or old.started_at is not new.started_at
begin
  select raise(abort, 'model attempt lineage, route, ordinal, and reason are immutable');
end;

drop trigger model_qualified_routes_are_not_deleted;
drop trigger model_qualified_routes_are_not_updated;
drop trigger model_qualified_routes_validate_provenance;
drop table model_qualified_routes;

drop trigger model_route_generations_are_not_deleted;
drop trigger model_route_generations_frozen_fields_are_immutable;
drop trigger model_route_generations_require_successful_snapshot;
drop index model_route_generations_single_active_idx;
drop table model_route_generations;

drop trigger model_discovery_entries_are_not_deleted;
drop trigger model_discovery_entries_are_not_updated;
drop trigger model_discovery_entries_require_successful_snapshot;
drop table model_discovery_entries;

drop trigger model_discovery_snapshots_are_not_deleted;
drop trigger model_discovery_snapshots_are_immutable;
drop table model_discovery_snapshots;

drop trigger model_registry_entries_are_not_deleted;
drop trigger model_registry_entries_frozen_fields_are_immutable;
drop index model_registry_entries_active_order_idx;
drop table model_registry_entries;
