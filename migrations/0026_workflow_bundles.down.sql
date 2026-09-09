-- Downgrade must never silently discard a recorded admission: a run admitted
-- under a host-installed bundle by a named principal cannot be re-expressed as
-- an unowned baseline run, and dropping the row would widen who may inspect it.
-- A database that never installed a bundle downgrades cleanly.
create temporary table workflow_bundles_downgrade_guard (
  admitted_rows integer not null check (admitted_rows = 0)
);
insert into workflow_bundles_downgrade_guard
select
  (select count(*) from bundle_run_admissions)
  + (select count(*) from workflow_bundles);
drop table workflow_bundles_downgrade_guard;

drop trigger bundle_run_admissions_are_not_deleted;
drop trigger bundle_run_admissions_are_immutable;
drop trigger console_run_links_reject_bundle_admitted_runs;
drop trigger bundle_run_admissions_reject_console_linked_runs;
drop trigger bundle_run_admissions_validate_rpc_principal;
drop index bundle_run_admissions_bundle_idx;
drop index bundle_run_admissions_principal_idx;
drop table bundle_run_admissions;

drop trigger workflow_bundles_are_not_deleted;
drop trigger workflow_bundles_are_immutable;
drop index workflow_bundles_definition_idx;
drop table workflow_bundles;
