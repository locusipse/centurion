-- Reverses 0029. The lease table goes first: it references
-- `command_executions`, and dropping the referenced table while a referencing
-- one still exists leaves a foreign key pointing at nothing.
drop index workspace_execution_leases_execution;

drop table workspace_execution_leases;

drop index command_executions_workspace;

drop index command_executions_activity;

drop table command_executions;
