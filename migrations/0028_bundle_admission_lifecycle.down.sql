-- Downgrade must never silently re-admit a withdrawn bundle. Retirement is the
-- only fact this migration adds that *narrows* what may be started, so dropping
-- the table while a retired version exists would return that version to
-- admitting new runs under a principal an operator had already stopped. A
-- database that retired nothing downgrades cleanly.
--
-- Publication is deliberately not guarded: it selects a version only for a start
-- that names no version, and no such start exists before this migration, so
-- losing the selection withdraws nothing that was previously reachable.
create temporary table workflow_bundle_lifecycle_downgrade_guard (
  retired_rows integer not null check (retired_rows = 0)
);
insert into workflow_bundle_lifecycle_downgrade_guard
select count(*) from workflow_bundle_lifecycle
where admission_state = 'retired';
drop table workflow_bundle_lifecycle_downgrade_guard;

drop trigger bundle_run_admissions_reject_withdrawn_bundles;
drop trigger workflow_bundle_lifecycle_rows_are_not_deleted;
drop trigger workflow_bundle_lifecycle_retirement_is_terminal;
drop trigger workflow_bundle_lifecycle_validate_update_selector;
drop trigger workflow_bundle_lifecycle_validate_insert_selector;
drop index workflow_bundle_lifecycle_name_idx;
drop index workflow_bundle_lifecycle_published_idx;
drop table workflow_bundle_lifecycle;
