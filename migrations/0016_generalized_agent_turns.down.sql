pragma defer_foreign_keys = on;

-- Downgrade must never discard generalized facts or service-plane audit.
create temporary table generalized_agent_turns_downgrade_guard (
  new_rows integer not null check (new_rows = 0)
);
insert into generalized_agent_turns_downgrade_guard
select
  (select count(*) from agent_turns)
  + (select count(*) from agent_turn_checkpoints)
  + (select count(*) from model_attempt_adapter_snapshots)
  + (
    select count(*) from model_attempts
    where record_version = 2
  )
  + (
    select count(*) from tool_calls
    where record_version = 2
  )
  + (select count(*) from artifacts)
  + (select count(*) from artifact_uploads)
  + (select count(*) from rpc_audit_entries);
drop table generalized_agent_turns_downgrade_guard;

drop trigger rpc_audit_entries_are_not_deleted;
drop trigger rpc_audit_entries_are_immutable;
drop table rpc_audit_entries;

drop trigger artifact_uploads_are_not_deleted;
drop trigger artifact_uploads_validate_progress;
drop trigger artifact_uploads_frozen_fields_are_immutable;
drop table artifact_uploads;
drop trigger agent_turn_checkpoints_validate_references;
drop trigger artifacts_are_not_deleted;
drop trigger artifacts_frozen_fields_are_immutable;
drop table artifacts;

drop index tool_calls_turn_batch_position_idx;
drop trigger tool_calls_generalized_fields_are_immutable;
drop trigger tool_calls_validate_generalized_lineage;
alter table tool_calls drop column batch_position;
alter table tool_calls drop column batch_ordinal;
alter table tool_calls drop column input_checkpoint_id;
alter table tool_calls drop column turn_id;
alter table tool_calls drop column record_version;

drop index model_attempts_turn_continuation_idx;
drop trigger model_attempts_generalized_fields_are_immutable;
drop trigger model_attempts_validate_generalized_lineage;
drop trigger model_attempt_adapter_snapshots_are_not_deleted;
drop trigger model_attempt_adapter_snapshots_are_immutable;
drop trigger model_attempt_adapter_snapshots_validate_lineage;
drop table model_attempt_adapter_snapshots;

alter table model_attempts drop column adapter_snapshot_id;
alter table model_attempts drop column input_checkpoint_id;
alter table model_attempts drop column continuation_ordinal;
alter table model_attempts drop column turn_id;
alter table model_attempts drop column record_version;

drop trigger agent_turn_checkpoints_are_not_deleted;
drop trigger agent_turn_checkpoints_are_immutable;
drop trigger agent_turn_checkpoints_require_next_ordinal;
drop trigger agent_turns_are_not_deleted;
drop trigger agent_turns_frozen_fields_are_immutable;
drop trigger agent_turns_terminal_are_immutable;
drop trigger agent_turns_validate_checkpoint_update;
drop trigger agent_turns_require_initial_checkpoint;
drop trigger agent_turns_require_next_ordinal;
drop trigger agent_turns_validate_lineage;
drop table agent_turn_checkpoints;
drop table agent_turns;

pragma defer_foreign_keys = off;
