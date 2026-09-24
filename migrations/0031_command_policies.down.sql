-- Reverses 0031. Triggers first, then the index, then the table.
drop trigger command_policies_stay_while_referenced;

drop trigger command_executions_require_a_projected_policy;

drop trigger command_policies_are_immutable;

drop index command_policies_entry;

drop table command_policies;
