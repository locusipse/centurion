drop index run_control_outcomes_run_idx;
drop index activities_run_control_idx;
drop index workflow_runs_owned_tree_idx;
drop index workflow_runs_control_recovery_idx;

drop table run_control_outcomes;

alter table activities drop column cancellation_generation;

alter table workflow_runs drop column cancellation_generation;
alter table workflow_runs drop column control_requested_at;
alter table workflow_runs drop column control_origin_run_id;
alter table workflow_runs drop column control_generation;
alter table workflow_runs drop column control_intent;
