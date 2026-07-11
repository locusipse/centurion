-- Rolls back 0001_workflow_core.up.sql.

drop trigger workflow_events_are_not_deleted;
drop trigger workflow_events_are_not_updated;
drop trigger workflow_events_advance_run_sequence;
drop trigger workflow_events_require_next_sequence;

drop index workflow_events_run_created_at_idx;
drop table workflow_events;

drop index workflow_runs_parent_created_at_idx;
drop index workflow_runs_root_created_at_idx;
drop index workflow_runs_status_updated_at_idx;
drop table workflow_runs;

drop trigger workflow_definitions_are_not_deleted;
drop trigger workflow_definitions_are_not_updated;
drop table workflow_definitions;
