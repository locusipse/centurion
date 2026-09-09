-- Structural enforcement of the bundle's authorized-principal set on admission,
-- required by ADR-0047. Migration 0026 made the admission's *identity*
-- structural — the recorded principal must match the request-ledger row it
-- names — but left its *authorization* to a single call site
-- (run_service::start_bundle_run). An admission is the read-authorization
-- target for a bundle-started run, so a row recorded for a principal the frozen
-- bundle never authorized would durably grant that principal read access to a
-- run it was never allowed to start. Every other invariant on these tables is
-- structural precisely so a second call site cannot weaken it; this one now is
-- too.
--
-- The membership test uses the same json_each shape the authorized-bundle page
-- query uses, so schema and query agree on what "authorized" means. An empty
-- authorized_principals_json array authorizes nobody, matching 0026's comment:
-- a bundle installed without principals is inert rather than open.
create trigger bundle_run_admissions_validate_bundle_authorization
before insert on bundle_run_admissions
when
  not exists (
    select 1
    from workflow_bundles, json_each(workflow_bundles.authorized_principals_json)
    where
      workflow_bundles.id = new.bundle_id
      and json_each.value = new.principal
  )
begin
  select raise(abort, 'a bundle run admission must name a principal the bundle authorizes');
end;
