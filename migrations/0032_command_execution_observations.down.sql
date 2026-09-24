-- Reverses 0032. The trigger and index go before the columns they cover.
drop trigger command_executions_keep_a_proven_recovery;

drop index command_executions_recovery;

alter table command_executions
drop column recovery_resolved_at;

alter table command_executions
drop column recovery_resolution;

alter table command_executions
drop column error_truncated;

alter table command_executions
drop column output_truncated;

alter table command_executions
drop column standard_error_bytes;

alter table command_executions
drop column standard_output_bytes;
